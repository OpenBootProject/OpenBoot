#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# The sideload window is proved writable by the debug core, the core that writes it, before the host is shown it (docs/debug-channel.md, "The window"; hardware run
# tadfu-p1: no page of the first window below 0x10008000000 could be written). The wiring, as source order:
#  1. dbg_prepare asks (sl_vstate = DBG_SLV_ASK) after it put the block into the mailbox and before it starts the core;
#  2. openboot_main waits for the answer (sideload_window_verify) right after dbg_prepare and before the display, the UI and the hold's menu;
#  3. the debug loop answers: dbg_poll_once calls window_verify_pass, which probes through dbg_sideload_scan_step and answers DBG_SLV_DONE after the block's numbers;
#  4. `sideload fd` and `sideload image` take the debug core's window (window_adopt) before their range checks.
set -u
here=$(cd "$(dirname "$0")" && pwd)
src=$here/../../openboot/src
fail=0
first() { grep -n -m1 -F "$1" "$2" | cut -d: -f1; }
bad() { echo "check_sl_verify: $1" >&2; fail=1; }

prep=$src/dbg/dbg_prepare.c
get=$(first 'sideload_window_get(' "$prep"); ask=$(first 'DBG_SLV_ASK' "$prep"); start=$(first 'smp_start_reserved(' "$prep")
{ [ -n "$get" ] && [ -n "$ask" ] && [ -n "$start" ] && [ "$get" -lt "$ask" ] && [ "$ask" -lt "$start" ]; } ||
    bad "dbg_prepare.c does not ask for the proof (DBG_SLV_ASK, line '$ask') between the window (line '$get') and the core's start (line '$start')"

m=$src/main.c
prepare=$(first 'dbg_prepare()' "$m"); verify=$(first 'sideload_window_verify()' "$m"); disp=$(first 'display_init()' "$m"); ui=$(first 'ui_boot_start(' "$m")
{ [ -n "$prepare" ] && [ -n "$verify" ] && [ "$prepare" -lt "$verify" ]; } || bad "main.c does not verify the window after dbg_prepare ('$prepare', '$verify')"
{ [ -n "$verify" ] && [ -n "$disp" ] && [ "$verify" -lt "$disp" ] && [ -n "$ui" ] && [ "$verify" -lt "$ui" ]; } || bad "main.c verifies the window after the display or the UI"
grep -q 'hold_verdict == HOLD_DEBUG && !dbg_rc' "$m" || bad "main.c verifies without checking that the debug core started"

core=$src/dbg/dbg_core.c
poll=$(first 'window_verify_pass(mb);' "$core"); fn=$(first 'static void window_verify_pass(' "$core")
{ [ -n "$fn" ] && [ -n "$poll" ] && [ "$fn" -lt "$poll" ]; } || bad "dbg_core.c: window_verify_pass is not called from dbg_poll_once"
grep -q 'dbg_sideload_scan_step(' "$core" || bad "dbg_core.c does not probe the window"
done_=$(first 'mb->sl_vstate = DBG_SLV_DONE' "$core"); res=$(first 'mb->sl_vesr = t->scan.bad_esr' "$core")
{ [ -n "$done_" ] && [ -n "$res" ] && [ "$res" -lt "$done_" ]; } || bad "dbg_core.c answers DONE before it has written the numbers of the proof"

sm=$src/sideload_main.c
n=$(grep -c 'window_adopt();' "$sm")
[ "$n" -ge 2 ] || bad "sideload_main.c: sideload fd and sideload image do not both take the debug core's window first ($n calls)"

[ "$fail" -eq 0 ] && echo "check_sl_verify: the debug core proves the window; the main core asks, waits, and uses what the core can write"
exit $fail
