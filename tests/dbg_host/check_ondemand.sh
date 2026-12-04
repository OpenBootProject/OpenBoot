#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# The on-demand debug hold (openboot/src/hold_ondemand.h): a debugusb record after a DARK verdict starts the debug core late. The rules that keep it safe, as source facts:
#  - the watch is read only: neither hold_ondemand*.c writes the port controller (no register write, no 4CC, no arming, no wake, no SPMI), and nothing in them is called from
#    the HPM poll but the note (hold_ondemand_vdm_seen); the start runs from the main loop's own call (hold_ondemand_service), outside the poll;
#  - the only caller of dbg_prepare_late is hold_ondemand.c, the only caller of smp_reclaim_dbg is dbg_prepare.c, and the debug core (dbg/ but dbg_prepare/dbg_main) knows neither;
#  - dbg_prepare_late takes the core back first, then makes the verdict DEBUG (sideload_window_init takes the window only for a debug hold), then starts it with the
#    same function the boot-time start uses (dbg_start_core), and dbg_start_core is the one place that starts the core (smp_start_reserved, wait_started);
#  - a boot that was not dark is never touched (od_init: verdict first) and the start is one attempt (od_started / starting latch), which the host tests prove.
set -u
here=$(cd "$(dirname "$0")" && pwd)
src=$here/../../openboot/src
# shellcheck source=lib_obsrc.sh
. "$here/lib_obsrc.sh"
fail=0
bad() { echo "check_ondemand: $1" >&2; fail=1; }

for f in "$src/hold_ondemand.c" "$src/hold_ondemand_core.c"; do
    [ -f "$f" ] || { bad "missing $f"; continue; }
    if grep -nE '(hpm_reg_write|hpm_arm_run|hpm_chip_wake|hpm_chip_open|hpm_arm_boot|tps6598x_|spmi_[a-z_]*\(|write32\(|write64\()' "$f" >&2; then
        bad "$(basename "$f") touches the port controller or MMIO: the watch is read only"
    fi
done
# the HPM poll notes, never starts: hpm_arm.c calls only hold_ondemand_vdm_seen / hold_ondemand_show / hold_ondemand.h
if grep -nE 'hold_ondemand_(service|init)|dbg_prepare_late' "$src/hpm_arm.c" >&2; then
    bad "hpm_arm.c starts or sets up the on-demand hold: the start belongs to the main loop"
fi
grep -q 'hold_ondemand_vdm_seen' "$src/hpm_arm.c" || bad "hpm_arm.c does not feed the VDM watch to the on-demand hold"
grep -q 'hold_ondemand_service();' "$src/dbg/dbg_main.c" || bad "dbg_main_loop does not call hold_ondemand_service"
grep -q 'hold_ondemand_init(dbg_rc)' "$src/main.c" || bad "main.c does not set the on-demand watch up from dbg_prepare's result"
# callers
n=$(grep -rln 'dbg_prepare_late(' "$src" | grep -v 'dbg/dbg_prepare\.[ch]$' | sed "s|$src/||")
[ "$n" = "hold_ondemand.c" ] || bad "dbg_prepare_late is called from: ${n:-nowhere} (only hold_ondemand.c may)"
n=$(grep -rln 'smp_reclaim_dbg(' "$src" | grep -v '/smp\.[ch]$' | sed "s|$src/||")
[ "$n" = "dbg/dbg_prepare.c" ] || bad "smp_reclaim_dbg is called from: ${n:-nowhere} (only dbg/dbg_prepare.c may)"
mapfile -t dbgc < <(ob_files "$src/dbg" '*.c')
ob_scan_count check_ondemand dbg-c "${#dbgc[@]}"
for f in "${dbgc[@]}"; do
    case "$f" in */dbg_prepare.c | */dbg_main.c) continue ;; esac
    grep -nE 'hold_ondemand|dbg_prepare_late|smp_reclaim_dbg' "$f" >&2 && bad "$(basename "$f"): the debug core knows the main core's on-demand start"
done
# order inside dbg_prepare_late: reclaim, then the verdict, then the window, then the start
pa="$src/dbg/dbg_prepare.c"
a=$(awk '/^int dbg_prepare_late\(void\)/{f=1} f&&/smp_reclaim_dbg\(\)/{print NR; exit}' "$pa")
b=$(awk '/^int dbg_prepare_late\(void\)/{f=1} f&&/hold_verdict = HOLD_DEBUG;/{print NR; exit}' "$pa")
c=$(awk '/^int dbg_prepare_late\(void\)/{f=1} f&&/sideload_window_init\(\);/{print NR; exit}' "$pa")
d=$(awk '/^int dbg_prepare_late\(void\)/{f=1} f&&/return dbg_start_core\(/{print NR; exit}' "$pa")
if [ -z "$a" ] || [ -z "$b" ] || [ -z "$c" ] || [ -z "$d" ] || ! [ "$a" -lt "$b" ] || ! [ "$b" -lt "$c" ] || ! [ "$c" -lt "$d" ]; then
    bad "dbg_prepare_late is not reclaim ($a) < verdict ($b) < window ($c) < start ($d)"
fi
# the one start: smp_start_reserved and wait_started appear in dbg_start_core only (the boot-time hold goes through it too)
s=$(grep -c 'smp_start_reserved(' "$pa")
[ "$s" -eq 1 ] || bad "dbg_prepare.c starts the core in $s places (dbg_start_core only)"
awk '/^static int dbg_start_core\(volatile/ && !/;$/{f=1} f&&/smp_start_reserved\(/{ok=1} END{exit ok?0:1}' "$pa" || bad "smp_start_reserved is not inside dbg_start_core"
grep -q 'return dbg_start_core(mb, cpu, mpidr);' "$pa" || bad "dbg_prepare does not start the core through dbg_start_core"
[ "$fail" -eq 0 ] || exit 1
echo "check_ondemand: ok"
