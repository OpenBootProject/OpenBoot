#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# Syntax check of win/input/obhid/kmdf and win/input/obhid/core against the NuGet WDK ARM64 headers (KMDF 1.15), and a grep of
# the INF for the lines the install depends on. Needs the cache of tools/win/fetch-wdk.sh.
set -euo pipefail

top=$(cd "$(dirname "$0")/../.." && pwd)
cd "$top/win/input/obhid"

wdk=$(bash "$top/tools/win/fetch-wdk.sh" --check) || exit 1
eval "$wdk"

ls kmdf/*.c >/dev/null 2>&1 || { echo "check_kmdf: no sources in win/input/obhid/kmdf" >&2; exit 1; }

cc=(clang --target=aarch64-pc-windows-msvc -fms-extensions -fms-compatibility -Wall -Werror
    -D_ARM64_ -D_KERNEL_MODE
    -isystem "$WDK_KM" -isystem "$WDK_KM_CRT" -isystem "$WDK_SHARED" -isystem "$SDK_SHARED" -isystem "$WDK_KMDF" -isystem "$WDK_CASEFIX"
    -Icore -Ikmdf -I"$top/shared/obhid")

for extra in "" "-DOBHID_TEST_INPUT"; do
    "${cc[@]}" $extra -fsyntax-only kmdf/*.c core/*.c
done

# The test input exists in the debug configuration and in no other (docs/obhid-debug.md section 6).
dbgnames='obhid_inject_(init|drain|body)|obhid_dbg_(start|poll|stop)\b|obhid_probe_(init|d0_entry|d0_exit|io)\b|obhid_core_route_inj\b'
# (captured first: grep -q closing the pipe early would fail clang under pipefail)
dbg_pp=$("${cc[@]}" -DOBHID_TEST_INPUT -E kmdf/*.c)
grep -Eq "$dbgnames" <<<"$dbg_pp" || { echo "check_kmdf: debug configuration lacks the test input" >&2; exit 1; }
rel_pp=$("${cc[@]}" -E kmdf/*.c)
if grep -Eq "$dbgnames" <<<"$rel_pp"; then
    echo "check_kmdf: default configuration references the test input" >&2
    exit 1
fi

for s in 'ACPI\\OBHD0001' LowerFilters Collections FnMode; do
    grep -q "$s" obhid.inf || { echo "check_kmdf: obhid.inf lacks $s" >&2; exit 1; }
done
# WinPE has no INF\MsHidKmdf.inf: the INF must be self-contained (and the checker must catch the Include/Needs form).
. "$top/tools/winpe/obhid-inf-lib.sh"
probs=$(obhid_inf_problems obhid.inf)
[ -z "$probs" ] || { echo "check_kmdf: obhid.inf: $probs" >&2; exit 1; }
bad=$(mktemp)
trap 'rm -f "$bad"' EXIT
# self-tests: each mutation must produce its own message (so deleting a rule fails here)
expect_problem() { # mutation-sed expected-text
    sed "$1" obhid.inf > "$bad"
    cmp -s obhid.inf "$bad" && { echo "check_kmdf: self-test mutation did nothing: $1" >&2; exit 1; }
    got=$(obhid_inf_problems "$bad")
    grep -qF -- "$2" <<<"$got" || { echo "check_kmdf: mutation '$1' not reported as '$2'" >&2; exit 1; }
}
# Include/Needs added on top of an otherwise valid INF: only the Include/Needs rule can catch it
sed 's/^AddService=obhid.*/&\nInclude=MsHidKmdf.inf\nNeeds=MsHidKmdf.NT.Services/' obhid.inf > "$bad"
got=$(obhid_inf_problems "$bad")
grep -qF 'references MsHidKmdf.inf via Include/Needs' <<<"$got" || { echo "check_kmdf: Include/Needs INF was accepted" >&2; exit 1; }
[ "$(grep -c . <<<"$got")" = 2 ] || { echo "check_kmdf: Include/Needs self-test did not isolate the rule: $got" >&2; exit 1; }
expect_problem 's/^CopyFiles=OBHID_Files/CopyFiles=OBHID_Files,@mshidkmdf.sys/' 'copies mshidkmdf.sys'
expect_problem 's/^obhid.sys$/obhid.sys\nmshidkmdf.sys/' 'copies mshidkmdf.sys'
expect_problem 's/^AddService=obhid,,/AddService=obhid,0x00000002,/' 'exactly one AddService'
expect_problem 's/,0x00010008,/,0x00010000,/' 'LowerFilters'
expect_problem 's/^AddReg=OBHID_HwAddReg//' 'LowerFilters'

# Source rules of the HID IOCTL and power path (design D§14 A1-A5). The rule function takes the paths so that every
# rule can be shown to fire on a mutated temp copy.
kmdf_problems() { # drv.c hid.c inf
    local drv=$1 hid=$2 inf=$3 n body
    n=$(grep -c 'PowerManaged = WdfFalse' "$drv" || true)
    [ "$n" -ge 3 ] || echo "queues: fewer than 3 'PowerManaged = WdfFalse' in obhid_drv.c ($n)"
    body=$(awk '/^NTSTATUS ObhidEvtD0Entry\(/ {f=1} f {print} f && /^}/ {exit}' "$drv")
    grep -q 'obhid_core_resume(' <<<"$body" || echo "d0entry: ObhidEvtD0Entry does not call obhid_core_resume("
    if grep -Eq 'PreviousState *(!=|==)' <<<"$body"; then echo "d0entry: ObhidEvtD0Entry depends on PreviousState"; fi
    local c
    for c in IOCTL_HID_GET_INPUT_REPORT IOCTL_HID_GET_INDEXED_STRING IOCTL_HID_DEVICERESET_NOTIFICATION; do
        grep -Eq "^[[:space:]]*case $c:" "$hid" || echo "ioctl: obhid_hid.c has no case $c"
    done
    if grep -Eq 'va\[|READ_REGISTER|WRITE_REGISTER' "$hid"; then echo "mmio: obhid_hid.c touches the mapped windows"; fi
    if grep -q 'SelectiveSuspendEnabled' "$inf"; then echo "inf: obhid.inf enables selective suspend"; fi
    # C12 debug page v2 glue: the probe block is fed from the power and IOCTL callbacks, and the IOCTL codes of
    # obhid_inject.h equal the WDK's
    local p
    for p in obhid_probe_init obhid_probe_d0_entry obhid_probe_d0_exit; do
        grep -q "$p(" "$drv" || echo "probe: obhid_drv.c does not call $p("
    done
    body=$(awk '/^NTSTATUS ObhidEvtD0Entry\(/ {f=1} f {print} f && /^}/ {exit}' "$drv")
    grep -q 'obhid_probe_d0_entry(' <<<"$body" || echo "probe: ObhidEvtD0Entry does not call obhid_probe_d0_entry("
    body=$(awk '/^NTSTATUS ObhidEvtD0Exit\(/ {f=1} f {print} f && /^}/ {exit}' "$drv")
    grep -q 'obhid_probe_d0_exit(' <<<"$body" || echo "probe: ObhidEvtD0Exit does not call obhid_probe_d0_exit("
    grep -q 'obhid_probe_io(' "$hid" || echo "probe: obhid_hid.c does not call obhid_probe_io("
    for c in GET_STRING GET_INDEXED_STRING GET_INPUT_REPORT; do
        grep -Fq "C_ASSERT(IOCTL_HID_$c == OBHID_IOCTL_$c)" "$hid" || echo "probe: obhid_hid.c lacks C_ASSERT(IOCTL_HID_$c == OBHID_IOCTL_$c)"
    done
    grep -Fq 'C_ASSERT(IOCTL_HID_SEND_IDLE_NOTIFICATION_REQUEST == OBHID_IOCTL_SEND_IDLE)' "$hid" ||
        echo "probe: obhid_hid.c lacks C_ASSERT(IOCTL_HID_SEND_IDLE_NOTIFICATION_REQUEST == OBHID_IOCTL_SEND_IDLE)"
    body=$(awk '/^static VOID obhid_dbg_poll\(/ {f=1} f {print} f && /^}/ {exit}' "$drv")
    grep -q '&pg->probe,' <<<"$body" || echo "page: obhid_dbg_poll does not copy the probe block"
    grep -Eq 'pg->inj_touch *=' <<<"$body" || echo "page: obhid_dbg_poll does not publish inj_touch"
    grep -Eq 'pg->inj_bad *=' <<<"$body" || echo "page: obhid_dbg_poll does not publish inj_bad"
    grep -q 'pg->diag,' <<<"$body" || echo "page: obhid_dbg_poll does not copy the diag words"
    body=$(awk '/^static VOID obhid_dbg_start\(/ {f=1} f {print} f && /^}/ {exit}' "$drv")
    grep -q 'tslots *= *OBHID_DBG_TSLOTS' <<<"$body" || echo "page: obhid_dbg_start does not set tslots"
    # Final review M3: one report deliverer. Only ObhidDeliverReports pops the report queue; a caller that finds a
    # delivery running sets `again` and leaves, the owner loops until `again` is clear; ReadReport forwards and calls it.
    body=$(awk '/^VOID ObhidDeliverReports\(/ {f=1} f {print} f && /^}/ {exit}' "$hid")
    grep -q 'obhid_queue_pop(' <<<"$body" || echo "deliver: ObhidDeliverReports does not pop the report queue"
    local all inb
    all=$(cat "$drv" "$hid" | grep -c 'obhid_queue_pop(' || true)
    inb=$(grep -c 'obhid_queue_pop(' <<<"$body" || true)
    [ "$all" = "$inb" ] || echo "deliver: obhid_queue_pop( occurs outside ObhidDeliverReports ($all in the glue, $inb in it)"
    # The ownership protocol lives in the pure core (obhid_deliver_enter/leave, host-tested); the glue must use it exactly:
    # owner comes from enter, the loop runs while owner, owner is re-set from leave, and each call sits between
    # WdfSpinLockAcquire(Dev->lock) and the next WdfSpinLockRelease(Dev->lock). No hand-written flag stores.
    grep -Eq '^[[:space:]]*owner = obhid_deliver_enter\(&Dev->dlv\) != 0;' <<<"$body" || echo "deliver: ObhidDeliverReports does not take ownership from obhid_deliver_enter"
    grep -Eq '^[[:space:]]*owner = obhid_deliver_leave\(&Dev->dlv\) != 0;' <<<"$body" || echo "deliver: ObhidDeliverReports does not release ownership through obhid_deliver_leave"
    grep -Eq '^[[:space:]]*while \(owner\)' <<<"$body" || echo "deliver: ObhidDeliverReports does not loop while owner"
    if grep -Eq 'owner = (TRUE|FALSE)|dlv\.(delivering|again) *=|Dev->(delivering|again)' <<<"$body"; then
        echo "deliver: ObhidDeliverReports touches the delivering/again state outside obhid_deliver_enter/leave"
    fi
    for c in enter leave; do
        awk -v c="obhid_deliver_$c(" '
            index($0, "WdfSpinLockAcquire(Dev->lock)") { held = 1 }
            index($0, "WdfSpinLockRelease(Dev->lock)") { held = 0 }
            index($0, c) && !/^[[:space:]]*\/[*]/ { n++; if (!held) bad++ }
            END { if (n != 1 || bad) exit 1 }' <<<"$body" ||
            echo "deliver: obhid_deliver_$c( is not called exactly once under Dev->lock in ObhidDeliverReports"
    done
    body=$(awk '/^static VOID ReadReport\(/ {f=1} f {print} f && /^}/ {exit}' "$hid")
    { grep -q 'WdfRequestForwardToIoQueue(Request, Dev->read_queue)' <<<"$body" && grep -q 'ObhidDeliverReports(Dev);' <<<"$body"; } ||
        echo "read: ReadReport does not forward to read_queue and call ObhidDeliverReports"
    if grep -q 'waits for the next timer tick' "$hid"; then echo "read: stale comment 'waits for the next timer tick'"; fi
    # No dev->lock across a completion, a requeue or a delivery (an inline HIDCLASS resubmit re-enters ReadReport).
    # Linear scan per function: every Acquire/Release pair in the glue is straight-line code.
    lock_scan "$drv" obhid_drv.c
    lock_scan "$hid" obhid_hid.c
}
lock_scan() { # file label
    awk -v lab="$2" '
        /^[A-Za-z_].*[A-Za-z0-9_]\(/ && !/;[[:space:]]*$/ { fn = $0; sub(/\(.*/, "", fn); n = split(fn, w, /[ *]+/); fn = w[n]; held = 0 }
        /^}/ { held = 0 }
        held > 0 && match($0, /(CompleteRead|WdfRequestComplete[A-Za-z]*|WdfRequestRequeue|ObhidDeliverReports)\(/) {
            print "lock: " lab " " fn "() holds dev->lock across " substr($0, RSTART, RLENGTH - 1)
        }
        /WdfSpinLockAcquire\(/ { held++ }
        /WdfSpinLockRelease\(/ { held-- }
    ' "$1"
}
probs=$(kmdf_problems kmdf/obhid_drv.c kmdf/obhid_hid.c obhid.inf)
[ -z "$probs" ] || { echo "check_kmdf: $probs" >&2; exit 1; }
bad_drv=$(mktemp); bad_hid=$(mktemp); bad_inf=$(mktemp)
trap 'rm -f "$bad" "$bad_drv" "$bad_hid" "$bad_inf"' EXIT
expect_kmdf() { # which(drv|hid|inf) mutation-sed expected-text
    cp kmdf/obhid_drv.c "$bad_drv"; cp kmdf/obhid_hid.c "$bad_hid"; cp obhid.inf "$bad_inf"
    local f; case $1 in drv) f=$bad_drv;; hid) f=$bad_hid;; inf) f=$bad_inf;; esac
    sed -i "$2" "$f"
    case $1 in
        drv) cmp -s kmdf/obhid_drv.c "$f" && { echo "check_kmdf: self-test mutation did nothing: $2" >&2; exit 1; };;
        hid) cmp -s kmdf/obhid_hid.c "$f" && { echo "check_kmdf: self-test mutation did nothing: $2" >&2; exit 1; };;
        inf) cmp -s obhid.inf "$f" && { echo "check_kmdf: self-test mutation did nothing: $2" >&2; exit 1; };;
    esac
    got=$(kmdf_problems "$bad_drv" "$bad_hid" "$bad_inf")
    grep -qF -- "$3" <<<"$got" || { echo "check_kmdf: mutation '$2' not reported as '$3'" >&2; exit 1; }
}
expect_kmdf drv '0,/PowerManaged = WdfFalse/s//PowerManaged = WdfUseDefault/' "queues:"
expect_kmdf drv '/^NTSTATUS ObhidEvtD0Entry(/,/^}/s/obhid_core_resume(/obhid_core_resume_off(/' "d0entry: ObhidEvtD0Entry does not call"
expect_kmdf drv '/^NTSTATUS ObhidEvtD0Entry(/,/^}/s/UNREFERENCED_PARAMETER(PreviousState);/if (PreviousState != WdfPowerDeviceD3Final) { }/' "d0entry: ObhidEvtD0Entry depends on PreviousState"
expect_kmdf hid 's/case IOCTL_HID_GET_INPUT_REPORT:/case IOCTL_HID_GET_INPUT_REPORT_X:/' "no case IOCTL_HID_GET_INPUT_REPORT"
expect_kmdf hid 's/case IOCTL_HID_GET_INDEXED_STRING:/case IOCTL_HID_GET_INDEXED_STRING_X:/' "no case IOCTL_HID_GET_INDEXED_STRING"
expect_kmdf hid 's/case IOCTL_HID_DEVICERESET_NOTIFICATION:/case IOCTL_HID_DEVICERESET_NOTIFICATION_X:/' "no case IOCTL_HID_DEVICERESET_NOTIFICATION"
expect_kmdf hid 's/^static VOID CompleteRead/static ULONG zz = READ_REGISTER_ULONG(0);\nstatic VOID CompleteRead/' "mmio:"
expect_kmdf hid 's/^static VOID CompleteRead/static ULONG zz2 = Dev->va[0];\nstatic VOID CompleteRead/' "mmio:"
# C12 rules: each fires on its own mutation
expect_kmdf drv '/^NTSTATUS ObhidEvtD0Entry(/,/^}/s/obhid_probe_d0_entry(/obhid_probe_x(/' "probe: ObhidEvtD0Entry does not call obhid_probe_d0_entry("
expect_kmdf drv '/^NTSTATUS ObhidEvtD0Exit(/,/^}/s/obhid_probe_d0_exit(/obhid_probe_x(/' "probe: ObhidEvtD0Exit does not call obhid_probe_d0_exit("
expect_kmdf drv 's/obhid_probe_init(/obhid_probe_x(/' "probe: obhid_drv.c does not call obhid_probe_init("
expect_kmdf hid 's/obhid_probe_io(/obhid_probe_x(/' "probe: obhid_hid.c does not call obhid_probe_io("
expect_kmdf hid 's/C_ASSERT(IOCTL_HID_GET_STRING == /C_ASSERT(IOCTL_HID_GET_STRING != /' "lacks C_ASSERT(IOCTL_HID_GET_STRING =="
expect_kmdf hid 's/C_ASSERT(IOCTL_HID_SEND_IDLE_NOTIFICATION_REQUEST == /C_ASSERT(IOCTL_HID_SEND_IDLE_NOTIFICATION_REQUEST != /' "lacks C_ASSERT(IOCTL_HID_SEND_IDLE_NOTIFICATION_REQUEST =="
expect_kmdf drv '/^static VOID obhid_dbg_poll(/,/^}/s/pg->inj_touch = /pg->zz = /' "page: obhid_dbg_poll does not publish inj_touch"
expect_kmdf drv '/^static VOID obhid_dbg_poll(/,/^}/s/pg->inj_bad = /pg->zz = /' "page: obhid_dbg_poll does not publish inj_bad"
expect_kmdf drv '/^static VOID obhid_dbg_poll(/,/^}/s/&pg->probe,/\&pg->zz,/' "page: obhid_dbg_poll does not copy the probe block"
expect_kmdf drv '/^static VOID obhid_dbg_poll(/,/^}/s/pg->diag,/pg->zz,/' "page: obhid_dbg_poll does not copy the diag words"
expect_kmdf drv 's/pg->tslots = OBHID_DBG_TSLOTS;/pg->tslots = 0;/' "page: obhid_dbg_start does not set tslots"
expect_kmdf inf '$a HKR,,"SelectiveSuspendEnabled",0x00010001,1' "inf: obhid.inf enables selective suspend"
# M3 rules (single deliverer): each fires on its own mutation
expect_kmdf hid '/^static VOID ReadReport(/,/^}/s/^    ObhidDeliverReports(Dev);$/&\n    (void)obhid_queue_pop(\&Dev->core.q, NULL, 0);/' "deliver: obhid_queue_pop( occurs outside ObhidDeliverReports"
expect_kmdf drv '/^VOID ObhidEvtTimer(/,/^}/s/^    obhid_core_poll(&dev->core);$/&\n    (void)obhid_queue_pop(\&dev->core.q, NULL, 0);/' "deliver: obhid_queue_pop( occurs outside ObhidDeliverReports"
expect_kmdf hid '/^VOID ObhidDeliverReports(/,/^}/s/obhid_queue_pop(/obhid_queue_peek(/' "deliver: ObhidDeliverReports does not pop the report queue"
expect_kmdf hid '/^VOID ObhidDeliverReports(/,/^}/s/owner = obhid_deliver_enter(&Dev->dlv) != 0;/owner = TRUE;/' "deliver: ObhidDeliverReports does not take ownership from obhid_deliver_enter"
expect_kmdf hid '/^VOID ObhidDeliverReports(/,/^}/s/owner = obhid_deliver_leave(&Dev->dlv) != 0;/Dev->dlv.delivering = FALSE; owner = FALSE;/' "deliver: ObhidDeliverReports does not release ownership through obhid_deliver_leave"
expect_kmdf hid '/^VOID ObhidDeliverReports(/,/^}/{/WdfSpinLockAcquire/{N;/obhid_deliver_leave(/s/^[^\n]*\n//}}' "deliver: obhid_deliver_leave( is not called exactly once under Dev->lock"
expect_kmdf hid '/^VOID ObhidDeliverReports(/,/^}/{/WdfSpinLockAcquire/{N;/obhid_deliver_enter(/s/^[^\n]*\n//}}' "deliver: obhid_deliver_enter( is not called exactly once under Dev->lock"
expect_kmdf hid '/^VOID ObhidDeliverReports(/,/^}/s/while (owner)/while (!owner)/' "deliver: ObhidDeliverReports does not loop while owner"
expect_kmdf hid '/^static VOID ReadReport(/,/^}/s/^    ObhidDeliverReports(Dev);$/    (void)Dev;/' "read: ReadReport does not forward to read_queue and call ObhidDeliverReports"
expect_kmdf hid '$a /* A report that arrives here waits for the next timer tick (4 ms). */' "read: stale comment"
expect_kmdf hid '/^VOID ObhidDeliverReports(/,/^}/{/len = obhid_queue_pop(/{n;d}}' "lock: obhid_hid.c ObhidDeliverReports() holds dev->lock across"
expect_kmdf hid '/^static NTSTATUS SetFeature(/,/^}/s/^    ObhidDeliverReports(Dev);/    WdfSpinLockAcquire(Dev->lock);\n&/' "lock: obhid_hid.c SetFeature() holds dev->lock across ObhidDeliverReports"
expect_kmdf drv '/^VOID ObhidEvtTimer(/,/^}/{/WdfSpinLockRelease/d}' "lock: obhid_drv.c ObhidEvtTimer() holds dev->lock across ObhidDeliverReports"
echo "check_kmdf: syntax clean (2 configurations), inf ok"
