#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# INPUT_SVC=core|tick (Makefile): the tick-hosted input service must not leak into a core image, and must not carry anything the guest's EL2 tick may not do.
#  1. Makefile: INPUT_SVC defaults to core, tick is the only other value, and the object list takes input_loop.o + input_vectors.o in both images and
#     el2_input_svc.o in a tick image only (in a tick image input_core_main is the launch helper, in a core image the service core).
#  2. el2_guest.c calls el2_work_tick and names no el2_input_svc; el2_work.c's use of el2_input_svc and the el2_input_svc_start of input_core.c sit inside
#     #ifdef INPUT_SVC_TICK. input_loop.c: the service core's code (park, input_poll_once, wait_spin, the obhid core hooks, ui_mtp_service) sits in the core
#     branch, the launch helper's (el2_work_tick, smp_posted, helper_next, el2_vcpu_boot) in the tick branch; the helper's input_core_main body (comments
#     stripped) names no print, spin, lock or allocation symbol, so its only wait is wait_wfi (a planted udelay must be refused: the self-test below).
#  3. el2_usbpt_kick.c's one printf is inside #ifndef INPUT_SVC_TICK (a guest core's EL2 does not print).
#  4. el2_input_svc.c, input_svc_tick.c and el2_work.c (comments stripped), and the bodies of wdt_tick_check (wdt.c) and wdt_tick_run (wdt_recipe.h), name no print,
#     wait, allocation or lock-spin symbol (a planted udelay in wdt_tick_check must be refused: the self-test below).
#  5. A built tree is consistent with its mode stamp build/input_svc_mode (the Makefile rewrites it on a mode change and rebuilds the three objects that read it).
# Usage: check_input_svc.sh
set -uo pipefail
here=$(cd "$(dirname "$0")" && pwd)
root=$here/../..
src=$root/openboot/src
mk=$root/openboot/Makefile
bld=$root/openboot/build
fail=0
bad() { echo "check_input_svc: $1" >&2; fail=1; }

strip() {
    awk '{ l = $0; out = ""
        while (length(l)) {
            if (inc) { i = index(l, "*/"); if (!i) { l = ""; break } l = substr(l, i + 2); inc = 0; continue }
            a = index(l, "/*"); b = index(l, "//")
            if (b && (!a || b < a)) { out = out substr(l, 1, b - 1); l = ""; break }
            if (a) { out = out substr(l, 1, a - 1); l = substr(l, a + 2); inc = 1; continue }
            out = out l; l = ""
        }
        print out }' "$1"
}

# inside FILE PATTERN BRANCH: every line matching PATTERN is in the BRANCH ("if" = after #ifdef/#ifndef INPUT_SVC_TICK-style opener, "else" = after its #else).
# Tracks one level of INPUT_SVC_TICK conditionals; prints the offending line numbers.
guarded() {
    local f=$1 pat=$2 want=$3
    awk -v pat="${pat//\\/\\\\}" -v want="$want" '
        /^#[[:space:]]*ifdef[[:space:]]+INPUT_SVC_TICK/  { st = "tick"; next }
        /^#[[:space:]]*ifndef[[:space:]]+INPUT_SVC_TICK/ { st = "core"; next }
        /^#[[:space:]]*else/  { if (st == "tick") st = "core"; else if (st == "core") st = "tick"; next }
        /^#[[:space:]]*endif/ { st = ""; next }
        $0 ~ pat { if (st != want) print NR }' "$f"
}

# 1
grep -qE '^INPUT_SVC \?= core$' "$mk" || bad "Makefile: INPUT_SVC does not default to core"
grep -qE 'ifneq \(\$\(INPUT_SVC\),core\)' "$mk" || bad "Makefile: no error for a value other than core or tick"
grep -qE 'filter tick,\$\(INPUT_SVC\)\),el2_input_svc\.o\) input_loop\.o input_vectors\.o' "$mk" || bad "Makefile: the object list is not (tick ? el2_input_svc.o) input_loop.o input_vectors.o"
grep -qE '^[[:space:]]+input_svc_tick\.o' "$mk" || bad "Makefile: input_svc_tick.o is not in the object list of both modes"
# 2
grep -q 'el2_input_svc' "$src/el2_guest.c" && bad "el2_guest.c names el2_input_svc (the tick runs it through el2_work_tick)"
grep -q 'el2_work_tick(' "$src/el2_guest.c" || bad "el2_guest.c: tick() does not call el2_work_tick"
l=$(guarded "$src/el2_work.c" 'el2_input_svc' tick); [ -z "$l" ] || bad "el2_work.c uses el2_input_svc outside #ifdef INPUT_SVC_TICK (lines $(echo $l))"
grep -q 'el2_input_svc_tick()' "$src/el2_work.c" || bad "el2_work.c: el2_work_tick does not call el2_input_svc_tick"
l=$(guarded "$src/input_core.c" 'el2_input_svc' tick); [ -z "$l" ] || bad "input_core.c uses el2_input_svc outside the tick branch (lines $(echo $l))"
l=$(guarded "$src/input_loop.c" 'park\(|input_poll_once|wait_spin|round_or_park|el2_obhid_core_start|el2_obhid_claim_take|ui_mtp_service|input_cmd_poll|input_svc_account|cpuperf_svc_hook' core)
[ -z "$l" ] || bad "input_loop.c: the service core's code is outside the core branch (lines $(echo $l))"
l=$(guarded "$src/input_loop.c" 'el2_vcpu_boot|el2_work_tick|smp_posted|helper_next|helper_runs|helper_vcpu_ms' tick)
[ -z "$l" ] || bad "input_loop.c: the launch helper's code is outside the tick branch (lines $(echo $l))"
# 3
# the arm line is printed before the guest runs on the main core; only the poll's line is the one a guest core would print
grep -B1 'usb2 phy kick (portsc1' "$src/el2_usbpt_kick.c" | grep -q 'ifndef INPUT_SVC_TICK' || bad "el2_usbpt_kick.c: the poll's printf is not under #ifndef INPUT_SVC_TICK"
# 4
deny='\b(printf|debug_printf|puts|putchar|iodev_console_write|lifeline_log_write|ui_log|udelay|spin_lock|malloc|memalign|heapblock_alloc|wfi|smc_msg_[a-z_]+|dart_map|mmu_add_mapping)[[:space:]]*\('
for f in el2_input_svc.c input_svc_tick.c el2_work.c; do
    if strip "$src/$f" | grep -nE "$deny" >&2; then
        bad "$f names a print, wait, allocation, lock-spin or bring-up symbol"
    fi
done
# the relay and the status line run on the tick as well: no print, wait, allocation or lock-spin symbol (the status line goes into the ring with lifeline_log_write, which is allowed there)
deny_tick=${deny//lifeline_log_write|/}
for f in el2_con_relay.c el2_con_relay_core.c el2_tick_status.c; do
    if strip "$src/$f" | grep -nE "$deny_tick" >&2; then
        bad "$f names a print, wait, allocation, lock-spin or bring-up symbol"
    fi
done
# fbody FILE FUNC: the definition of FUNC (its line at column 0 to the first line that is exactly `}`), comments stripped
fbody() { strip "$1" | awk -v f="$2" '!on && /^[a-z]/ && index($0, f "(") { on = 1 } on { print } on && /^}/ { exit }'; }
wdt_ok() { # wdt.c recipe.h: the two bodies exist and name nothing denied
    local b
    b=$(fbody "$1" wdt_tick_check); [ -n "$b" ] || { echo "no wdt_tick_check in $1" >&2; return 1; }
    ! grep -nE "$deny" <<<"$b" >&2 || return 1
    b=$(fbody "$2" wdt_tick_run); [ -n "$b" ] || { echo "no wdt_tick_run in $2" >&2; return 1; }
    ! grep -nE "$deny" <<<"$b" >&2 || return 1
}
wdt_ok "$src/wdt.c" "$src/wdt_recipe.h" || bad "wdt_tick_check or wdt_tick_run is missing or names a print, wait, allocation, lock-spin or bring-up symbol"
# self-test: the same bodies with one udelay planted in wdt_tick_check must be refused
st=$(mktemp -d) && trap 'rm -rf "$st"' EXIT
sed 's/^    if (!wdt_is_v3)$/    udelay(1);\n    if (!wdt_is_v3)/' "$src/wdt.c" >"$st/wdt.c"
if cmp -s "$src/wdt.c" "$st/wdt.c"; then bad "self-test: the udelay mutant did not apply to wdt.c"
elif wdt_ok "$st/wdt.c" "$src/wdt_recipe.h" 2>/dev/null; then bad "self-test: a udelay in wdt_tick_check was accepted"; fi
# the launch helper: the second input_core_main of input_loop.c (the one in the tick branch); its wait is wait_wfi and nothing else
hdeny="$deny|wait_spin|park|input_poll_once|ui_mtp_service|input_cmd_poll"
helper_ok() { # input_loop.c
    local b
    b=$(strip "$1" | awk '/^u64 input_core_main\(/ { n++ } n == 2 { print } n == 2 && /^}/ { exit }')
    [ -n "$b" ] || { echo "no helper input_core_main in $1" >&2; return 1; }
    grep -qE 'el2_work_tick(_helper)?\(' <<<"$b" && grep -q 'wait_wfi(' <<<"$b" || { echo "the helper does not call el2_work_tick and wait_wfi" >&2; return 1; }
    ! grep -nE "$hdeny" <<<"$b" >&2
}
helper_ok "$src/input_loop.c" || bad "the launch helper's input_core_main is missing, lacks el2_work_tick/wait_wfi or names a print, spin, lock, allocation or service-core symbol"
sed 's/^        t_prev = now;$/        t_prev = now;\n        udelay(1);/' "$src/input_loop.c" >"$st/input_loop.c"
if cmp -s "$src/input_loop.c" "$st/input_loop.c"; then bad "self-test: the udelay mutant did not apply to input_loop.c"
elif helper_ok "$st/input_loop.c" 2>/dev/null; then bad "self-test: a udelay in the launch helper was accepted"; fi
# 5
if [ -f "$bld/input_svc_mode" ]; then
    mode=$(cat "$bld/input_svc_mode")
    case $mode in
        core) [ -f "$bld/input_loop.o" ] && [ -f "$bld/input_vectors.o" ] || bad "build/: mode core but input_loop.o or input_vectors.o is missing" ;;
        tick) [ -f "$bld/el2_input_svc.o" ] && [ -f "$bld/input_loop.o" ] && [ -f "$bld/input_vectors.o" ] || bad "build/: mode tick but el2_input_svc.o, input_loop.o or input_vectors.o is missing" ;;
        *) bad "build/input_svc_mode says '$mode'" ;;
    esac
    [ -f "$bld/input_svc_tick.o" ] || bad "build/: input_svc_tick.o is missing"
fi
if [ "$fail" = 0 ]; then echo "check_input_svc: PASS (INPUT_SVC=core|tick wiring)"; fi
exit $fail
