#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# The hold module's call order (design B3): in openboot_main dbg_hold_detect runs after pmgr_init and before the debug core, the display, the UI,
# run_actions and every other call that can reach the NVMe controller; and a hold entered after nvme_init is refused, not served.
set -u
here=$(cd "$(dirname "$0")" && pwd)
src=$here/../../openboot/src
fail=0
line() { grep -n -m1 -F "$1" "$src/main.c" | cut -d: -f1; }
hold=$(line 'dbg_hold_detect()'); pm=$(line 'pmgr_init();')
if [ -z "$hold" ] || [ -z "$pm" ] || [ "$hold" -le "$pm" ]; then
    echo "check_hold_order: dbg_hold_detect is not after pmgr_init in main.c" >&2; fail=1
fi
for later in 'dbg_prepare()' 'display_init()' 'ui_boot_start(' 'run_actions(lp_sip0)'; do
    l=$(grep -n -F "$later" "$src/main.c" | grep -v '^[0-9]*:#include\|^[0-9]*:void run_actions' | head -1 | cut -d: -f1)
    if [ -n "$l" ] && [ -n "$hold" ] && [ "$l" -lt "$hold" ]; then
        echo "check_hold_order: '$later' (main.c:$l) runs before dbg_hold_detect (main.c:$hold)" >&2; fail=1
    fi
done
# openboot_main has no NVMe command of its own (the banner and the shutdown are not commands); the debug core and the launch own them
if grep -nE 'nvme_(init|read|write|flush|exec)' "$src/main.c" >&2; then
    echo "check_hold_order: main.c calls the NVMe driver" >&2; fail=1
fi
# the hold module itself starts no NVMe command, and it has no proxy loop past the detection: a host that is present gets KIS, not the m1n1 proxy
if grep -nE 'nvme_(init|read|write|flush|exec)' "$src/dbg_hold.c" >&2; then
    echo "check_hold_order: dbg_hold.c calls the NVMe driver" >&2; fail=1
fi
if grep -rn 'dbg_hold_run\|dbg_hold_resume\|P_OB_RESUME' "$src" >&2; then
    echo "check_hold_order: the m1n1-proxy hold loop (dbg_hold_run / P_OB_RESUME) is back" >&2; fail=1
fi
n=$(grep -c 'uartproxy_run(NULL)' "$src/dbg_hold.c")
if [ "$n" -ne 1 ]; then
    echo "check_hold_order: dbg_hold.c runs the proxy loop $n times (the detection only: once)" >&2; fail=1
fi
# a host present (HOLD_DEBUG): the debug core starts first, then the console says so (KIS up, autoboot off), and the policy input carries the hold
dp=$(grep -n -F 'dbg_prepare()' "$src/main.c" | grep -v '^[0-9]*:#include' | head -1 | cut -d: -f1)
dl=$(grep -n -F 'hold: verdict=debug (%s)' "$src/main.c" | head -1 | cut -d: -f1)
if [ -z "$dp" ] || [ -z "$dl" ] || [ "$dl" -le "$dp" ]; then
    echo "check_hold_order: main.c does not say 'hold: verdict=debug (%s)' after dbg_prepare" >&2; fail=1
fi
grep -F 'hold: verdict=debug (%s)' "$src/main.c" | grep -q '"host present"' || { echo "check_hold_order: main.c does not name 'host present' on that line" >&2; fail=1; }
# a sideload from a debug-hold session inherits the verdict: dbg_hold_detect decides it before the plug check, the gadget and the proxy loop, and says so
hd="$src/dbg_hold.c"
il=$(grep -n -F 'sideload_hold_inherited()' "$hd" | head -1 | cut -d: -f1)
ml=$(grep -n -F 'hold: verdict=debug (inherited from the previous image)' "$hd" | head -1 | cut -d: -f1)
if [ -z "$il" ] || [ -z "$ml" ]; then
    echo "check_hold_order: dbg_hold.c has no inherited verdict (sideload_hold_inherited, 'hold: verdict=debug (inherited from the previous image)')" >&2; fail=1
else
    for later in 'hold_decide(&start' 'usb_phy_bringup(' 'usb_iodev_init()' 'uartproxy_run(NULL)'; do
        l=$(grep -n -F "$later" "$hd" | grep -v '^[0-9]*: *\*\|^[0-9]*: */\*' | head -1 | cut -d: -f1)
        if [ -n "$l" ] && [ "$l" -lt "$il" ]; then
            echo "check_hold_order: dbg_hold.c: '$later' (line $l) runs before the inherited verdict (line $il)" >&2; fail=1
        fi
    done
    # the inherited branch ends in a return before any of them: no gadget, no window
    sed -n "${il},$((il + 8))p" "$hd" | grep -q 'return hold_verdict' || { echo "check_hold_order: the inherited branch of dbg_hold_detect does not return before the detector" >&2; fail=1; }
fi
grep -q 'in->debug_hold = hold_verdict == HOLD_DEBUG' "$src/uefi_launch.c" || { echo "check_hold_order: boot_inputs does not feed the debug hold to the boot policy" >&2; fail=1; }
grep -q 'if (in->debug_hold)' "$src/boot_policy.c" || { echo "check_hold_order: boot_policy does not stop an autoboot on debug_hold" >&2; fail=1; }
# the request tail after the sync bytes is read through proxy_read_bounded while the hold's idle hook is set: a blocking iodev_read there lets a stalled host
# hang the boot past the hold's windows
if ! grep -q 'proxy_read_bounded' "$src/uartproxy.c" || ! grep -B5 'proxy_read_bounded(&ops' "$src/uartproxy.c" | grep -q 'uartproxy_idle'; then
    echo "check_hold_order: uartproxy.c does not read the request tail with proxy_read_bounded under uartproxy_idle" >&2; fail=1
fi
# the DARK decision comes before everything that starts, prepares or waits for the debug core
pa="$src/dbg/dbg_prepare.c"
d=$(grep -n 'hold_debug_core_action(hold_verdict)' "$pa" | head -1 | cut -d: -f1)
for later in 'dbg_usb_prepare(' 'dbg_dart_setup(' 'smp_start_reserved(' 'wait_started(mb)'; do
    l=$(grep -n -F "$later" "$pa" | grep -v 'static bool wait_started' | tail -1 | cut -d: -f1)
    if [ -z "$d" ] || [ -z "$l" ] || [ "$l" -le "$d" ]; then
        echo "check_hold_order: dbg_prepare.c: '$later' (line ${l:-?}) is not after the DARK decision (line ${d:-?})" >&2; fail=1
    fi
done
# main.c: a dark result must not be the failed state, and the watchdog is looked at once when no debug core exists
grep -q 'DBG_PREPARE_DARK ? UI_DBG_OFF' "$src/main.c" || { echo "check_hold_order: main.c shows a dark debug core as failed" >&2; fail=1; }
grep -q 'wdt_recheck()' "$src/main.c" || { echo "check_hold_order: main.c does not recheck the watchdog without a debug core" >&2; fail=1; }
# the previous boot's log is read before the init clears it: openboot_main calls lifeline_log_boot, never the init
grep -q 'lifeline_log_boot()' "$src/main.c" && ! grep -q 'lifeline_log_init()' "$src/main.c" || { echo "check_hold_order: main.c does not read the previous log before the init (lifeline_log_boot)" >&2; fail=1; }
[ "$fail" -eq 0 ] || exit 1
echo "check_hold_order: ok"
