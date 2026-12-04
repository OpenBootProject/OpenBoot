#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# The obans INF binds ACPI\OBNV0001 by _HID only, as a boot-start SCSIAdapter miniport, each value in its own section; only the Storport glue includes
# storport.h; the glue calls the core's reset-side release (a call, not a comment), polls from a timer, and the build is read-only (no write switch outside
# the core's own default). The bounce release goes through ob_gate_quiet_point, which completes the due tags before it releases (a release first is undone by
# the completion). Every cl line of build.cmd that compiles the driver or nvme_tcb.c (the kernel line and the rdbench line) pins NVME_NO_WRITE=1.
# Self-test: a decoy StartType, a _CID, a comment-only quiet-point call, a missing timer, a release-before-collect order and the define dropped from either cl line must each fail.
# Usage: check_obans_inf.sh
set -u
here=$(cd "$(dirname "$0")" && pwd)
ob=$here/../../win/obans
inf=$ob/obans.inf
glue=$ob/storport/obans_storport.c
gate=$ob/storport/obans_gate.h
fail=0
bad() { echo "check_obans_inf: FAIL: $*" >&2; fail=1; }
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

# the INF with ';' comments and blanks removed, each line prefixed with its [section]
sections() { awk '{ sub(/[ \t]*;.*/, ""); gsub(/\r/, ""); if ($0 ~ /^[ \t]*$/) next
    if ($0 ~ /^\[/) { sec = $0; next } print sec "|" $0 }' "$1"; }
# the C file with comments removed
nocomment() { awk '{ l = $0; out = ""
    while (length(l)) {
        if (inc) { i = index(l, "*/"); if (!i) { l = ""; break } l = substr(l, i + 2); inc = 0; continue }
        a = index(l, "/*"); b = index(l, "//")
        if (b && (!a || b < a)) { out = out substr(l, 1, b - 1); l = ""; break }
        if (a) { out = out substr(l, 1, a - 1); l = substr(l, a + 2); inc = 1; continue }
        out = out l; l = ""
    } print out }' "$1"; }

check_gate() { # file: in ob_gate_quiet_point the collect call comes before obans_bounce_release, both calls outside comments
    nocomment "$1" | awk '/ob_gate_quiet_point\(/ { f = 1 } f && /[^a-z_]collect\(ctx/ { c = NR } f && /[^a-z_]obans_bounce_release\(/ { r = NR }
        END { exit !(c && r && c < r) }' || { echo "gate: ob_gate_quiet_point must call collect before obans_bounce_release"; return 1; }
}

check_inf() { # file; prints the failures, returns 1 on any
    local f=$1 s rc=0 m
    s=$(sections "$f")
    m() { printf '%s\n' "$s" | grep -Eq "$1" || { echo "INF: $2"; rc=1; }; }
    m '^\[obans\.NTarm64\.10\.0\.\.\.16299\]\|%DeviceName% *= *obans_Install, *ACPI\\OBNV0001$' 'hardware id ACPI\OBNV0001 in the model section'
    [ "$(printf '%s\n' "$s" | grep -c '|%DeviceName% *=')" = 1 ] || { echo "INF: more than one hardware id line"; rc=1; }
    m '^\[Version\]\|Class *= *SCSIAdapter$' 'Class=SCSIAdapter in [Version]'
    m '^\[Version\]\|CatalogFile *= *obans\.cat$' 'CatalogFile in [Version]'
    m '^\[Version\]\|DriverVer *=' 'DriverVer in [Version]'
    m '^\[obans_Service\]\|ServiceType *= *1$' 'ServiceType 1 in [obans_Service]'
    m '^\[obans_Service\]\|StartType *= *0$' 'StartType 0 in [obans_Service]'
    m '^\[obans_Service\]\|ErrorControl *= *1$' 'ErrorControl 1 in [obans_Service]'
    m '^\[obans_Service\]\|LoadOrderGroup *= *"SCSI miniport"$' 'LoadOrderGroup in [obans_Service]'
    m '^\[obans_Service\]\|AddReg *= *obans_PnpInterface$' 'the service adds obans_PnpInterface'
    m '^\[obans_PnpInterface\]\|HKR, *"Parameters\\PnpInterface", *17, *0x00010001, *1$' 'Parameters\PnpInterface 17 (ACPIBus) = 1 in [obans_PnpInterface]'
    printf '%s\n' "$s" | grep -Eq 'PNP0|_CID' && { echo "INF: PNP0 or _CID"; rc=1; }
    return $rc
}

check_glue() { # file
    local f=$1 c rc=0 bad_calls
    c=$(nocomment "$f")
    # the device is enumerated by ACPI.sys: Storport matches the PDO's bus type (ACPIBus) to AdapterInterfaceType, no match is STATUS_NO_SUCH_DEVICE (problem 31)
    printf '%s\n' "$c" | grep -Eq 'h\.AdapterInterfaceType *= *ACPIBus;' || { echo "glue: AdapterInterfaceType is not ACPIBus (AddDevice would fail with STATUS_NO_SUCH_DEVICE)"; rc=1; }
    # guest RAM starts at 1 TiB: the uncached extension must be allowed above 4 GiB (Dma64BitAddresses 2/3/4), else StorPortGetUncachedExtension returns NULL
    printf '%s\n' "$c" | grep -Eq 'c->Dma64BitAddresses *= *SCSI_DMA64_MINIPORT_(FULL64BIT_SUPPORTED|FULL64BIT_NO_BOUNDARY_REQ_SUPPORTED|64BIT_ONE_4GB_SUPPORTED);' || { echo "glue: Dma64BitAddresses allows only the low 4 GiB (no RAM there: the uncached extension fails, FindAdapter returns NOT_FOUND)"; rc=1; }
    # queue depth: a disk behind this miniport must be allowed many outstanding requests (the INQUIRY CmdQue bit is pinned by the obans_host scsi group)
    for fld in 'c->TaggedQueuing *= *TRUE;' 'c->MultipleRequestPerLu *= *TRUE;' 'c->MaxNumberOfIO *= *tags;' 'c->MaxIOsPerLun *= *tags;' 'c->InitialLunQueueDepth *= *tags;' 'h\.HwBuildIo *= *ObBuildIo;' 'h\.TaggedQueuing *= *TRUE;' 'h\.MultipleRequestPerLu *= *TRUE;'; do
        printf '%s\n' "$c" | grep -Eq "$fld" || { echo "glue: lacks $fld (queue depth: Storport would send one request at a time)"; rc=1; }
    done
    printf '%s\n' "$c" | grep -Eq '\bob_gate_quiet_point\(' || { echo "glue: no call of ob_gate_quiet_point (the bounce release)"; rc=1; }
    printf '%s\n' "$c" | grep -Eq 'StorPortNotification\(RequestTimerCall' || { echo "glue: no poll timer (RequestTimerCall)"; rc=1; }
    # each piece of the reset contract sits in the function that does it, not just somewhere in the file
    for fw in 'ObReset:ob_gate_hold_srbs\(' 'ObReset:ob_gate_drop_srbs\(' 'ObReset:StorPortPause\(' 'ObReset:VANS_GSTAT_PAUSE' 'ObTickDpc:StorPortResume\(' 'ObTickDpc:VANS_GSTAT_RESUME' 'ObTickDpc:obans_orphan_mask\(' 'ObBusResetCb:SRB_STATUS_BUS_RESET' 'ObCollect:SRB_STATUS_BUS_RESET'; do
        printf '%s\n' "$c" | awk -v f="${fw%%:*}" '$0 ~ "^[A-Za-z].* " f "\\(" { p = 1 } p { print } p && /^}/ { exit }' | grep -Eq "\\b${fw#*:}" ||
            { echo "glue: ${fw%%:*} lacks ${fw#*:} (the reset completes its SRBs with BUS_RESET, holds the direct READs, pauses; the tick resumes)"; rc=1; }
    done
    # the clock read is checked and goes through ob_clock_us; every loop that tests ObNowUs also counts iterations (a clock that never advances must not hang it)
    printf '%s\n' "$c" | grep -Eq '= *StorPortQueryPerformanceCounter\(' || { echo "glue: the StorPortQueryPerformanceCounter status is not assigned"; rc=1; }
    printf '%s\n' "$c" | grep -Eq '\bob_clock_us\(' || { echo "glue: ObNowUs does not go through ob_clock_us"; rc=1; }
    printf '%s\n' "$c" | grep -E '(for \(|\} *while).*ObNowUs\(' | grep -qv 'iters' && { echo "glue: a loop tests ObNowUs without an iteration counter"; rc=1; }
    printf '%s\n' "$c" | grep -Eq '\bobans_poll\(' || { echo "glue: no obans_poll"; rc=1; }
    bad_calls=$(printf '%s\n' "$c" | grep -oE '\bobans_[a-z0-9_]+\(' | grep -vE '^obans_(start|scsi|isr|poll|complete|reset|bounce_release|orphan_mask|prp_direct_ok|native_start|native_attach|service|release|scsi_prepare|kick|cq_peek|irq_mask|irq_unmask|reap)\($' | sort -u)
    [ -z "$bad_calls" ] || { echo "glue: core call outside the public interface: $bad_calls"; rc=1; }
    printf '%s\n' "$c" | grep -nE 'OBANS_WRITE_GATE_ID|NVME_WRITE_GATE|NVME_NO_WRITE' && { echo "glue: write switch"; rc=1; }
    return $rc
}

# build.cmd with its ^ continuations joined. The driver cl line (obans_storport.c) takes its defines from %DRVDEF%, the rdbench cl line (nvme_tcb.c) from
# %BENCHDEF%. DRVDEF is /DNVME_NO_WRITE=1 unless the "write <id>" argument set OBANS_WGATE, and then it is the gate and not NVME_NO_WRITE, or the "release" argument set OBANS_REL, and then it is /DOBANS_RELEASE=1 alone; BENCHDEF is
# /DNVME_NO_WRITE=1 always. The write gate is named in exactly that one line of build.cmd, and the INF is stamped with the gate before Inf2Cat.
check_build() {
    local j cl drv bench rc=0
    j=$(sed -e ':a' -e '/\^$/{N;s/\^\n//;ba' -e '}' "$1")
    cl=$(printf '%s\n' "$j" | grep -E '^[[:space:]]*cl .*(nvme_tcb\.c|obans_storport\.c)')
    [ "$(printf '%s\n' "$cl" | grep -c .)" = 2 ] || { echo "build.cmd: want two cl lines compiling the driver or nvme_tcb.c"; return 1; }
    drv=$(printf '%s\n' "$cl" | grep 'obans_storport\.c')
    bench=$(printf '%s\n' "$cl" | grep 'nvme_tcb\.c')
    printf '%s\n' "$drv" | grep -q '%DRVDEF%' || { echo "build.cmd: the driver cl line does not take %DRVDEF%"; rc=1; }
    printf '%s\n' "$drv" | grep -qE 'NVME_NO_WRITE|WRITE_GATE|BENCHDEF' && { echo "build.cmd: the driver cl line names a define itself"; rc=1; }
    printf '%s\n' "$bench" | grep -q '%BENCHDEF%' || { echo "build.cmd: the rdbench cl line does not take %BENCHDEF%"; rc=1; }
    printf '%s\n' "$bench" | grep -qE 'NVME_NO_WRITE|WRITE_GATE|DRVDEF' && { echo "build.cmd: the rdbench cl line names a define itself"; rc=1; }
    [ "$(printf '%s\n' "$j" | grep -cxF 'set "DRVDEF=/DNVME_NO_WRITE=1"')" = 1 ] || { echo "build.cmd: default DRVDEF is not /DNVME_NO_WRITE=1 once"; rc=1; }
    [ "$(printf '%s\n' "$j" | grep -cxF 'if defined OBANS_WGATE set "DRVDEF=/DOBANS_WRITE_GATE_ID=\"%OBANS_WGATE%\""')" = 1 ] || { echo "build.cmd: the gate define is not set once, guarded by OBANS_WGATE"; rc=1; }
    [ "$(printf '%s\n' "$j" | grep -cxF 'if defined OBANS_REL set "DRVDEF=/DOBANS_RELEASE=1"')" = 1 ] || { echo "build.cmd: the release define is not set once, guarded by OBANS_REL, with no NVME_NO_WRITE and no gate"; rc=1; }
    [ "$(printf '%s\n' "$j" | grep -c 'DRVDEF=')" = 3 ] || { echo "build.cmd: DRVDEF is set other than by the three lines"; rc=1; }
    [ "$(printf '%s\n' "$j" | grep -c 'OBANS_REL=')" = 2 ] && printf '%s\n' "$j" | grep -qxF 'set "OBANS_REL="' &&
        printf '%s\n' "$j" | grep -qxF 'if /i "%~1"=="release" set "OBANS_REL=1"' || { echo "build.cmd: OBANS_REL is set other than empty and by the release argument"; rc=1; }
    [ "$(printf '%s\n' "$j" | grep -cxF 'set "BENCHDEF=/DNVME_NO_WRITE=1"')" = 1 ] && [ "$(printf '%s\n' "$j" | grep -c 'BENCHDEF=')" = 1 ] || { echo "build.cmd: BENCHDEF is not set once to /DNVME_NO_WRITE=1"; rc=1; }
    [ "$(printf '%s\n' "$j" | grep -c 'OBANS_WGATE=')" = 2 ] && printf '%s\n' "$j" | grep -qxF 'set "OBANS_WGATE="' &&
        printf '%s\n' "$j" | grep -qxF 'if /i "%~1"=="write" set "OBANS_WGATE=%~2"' || { echo "build.cmd: OBANS_WGATE is set other than empty and by the write argument"; rc=1; }
    [ "$(printf '%s\n' "$j" | grep -v '^rem ' | grep -c 'OBANS_WRITE_GATE_ID')" = 1 ] && ! printf '%s\n' "$j" | grep -v '^rem ' | grep -q 'NVME_WRITE_GATE' || { echo "build.cmd: the write gate is named other than in the one DRVDEF line"; rc=1; }
    printf '%s\n' "$j" | awk '/^if defined OBANS_WGATE powershell .*inf-mode\.ps1/ { i = NR } /^stampinf/ { s = NR } END { exit !(i && s && i < s) }' || { echo "build.cmd: the INF is not stamped with the gate before stampinf"; rc=1; }
    return $rc
}

[ -f "$inf" ] || { echo "check_obans_inf: FAIL: no obans.inf" >&2; exit 1; }
out=$(check_inf "$inf") || bad "$out"
out=$(check_glue "$glue") || bad "$out"
out=$(check_gate "$gate") || bad "$out"

inc=$(grep -rlE '^[[:space:]]*#[[:space:]]*include[[:space:]]*[<"]storport\.h[>"]' "$ob" || true)
[ "$inc" = "$glue" ] || bad "storport.h is included by: ${inc:-nothing} (want only obans_storport.c)"
out=$(check_build "$ob/build.cmd") || bad "$out"
grep -q 'obans: build ok' "$ob/build.cmd" || bad "build.cmd ok line"

# self-test: each planted mutation must be refused, the control accepted
mut_inf() { # name sed-script
    sed -e "$2" "$inf" > "$tmp/$1.inf"
    cmp -s "$tmp/$1.inf" "$inf" && { bad "self-test: INF mutation $1 did not apply"; return; }
    check_inf "$tmp/$1.inf" >/dev/null && bad "self-test: planted INF mutation $1 was accepted"
}
mut_glue() { # name sed-args
    local n=$1; shift
    sed "$@" "$glue" > "$tmp/$n.c"
    cmp -s "$tmp/$n.c" "$glue" && { bad "self-test: glue mutation $n did not apply"; return; }
    check_glue "$tmp/$n.c" >/dev/null && bad "self-test: planted glue mutation $n was accepted"
}
mut_build() { # name sed-script
    sed -e "$2" "$ob/build.cmd" > "$tmp/$1.cmd"
    cmp -s "$tmp/$1.cmd" "$ob/build.cmd" && { bad "self-test: build mutation $1 did not apply"; return; }
    check_build "$tmp/$1.cmd" >/dev/null && bad "self-test: planted build mutation $1 was accepted"
}
# a decoy StartType = 0 in another section, while the service says 3
mut_inf decoy-starttype '/^StartType *= *0/s/0/3/; /^\[obans_PnpInterface\]/a StartType = 0'
mut_inf cid '/^%DeviceName% *= *obans_Install/a ;; x\n[obans_cid]\nCompatibleIDs = ACPI\\PNP0A08'
mut_glue comment-only-quiet-point 's/^\( *\)ob_gate_quiet_point(/\1\/\/ ob_gate_quiet_point(/'
mut_glue internal-interface-type 's/AdapterInterfaceType = ACPIBus;/AdapterInterfaceType = Internal;/'
mut_inf pnp-interface-internal 's/"Parameters\\PnpInterface", 17,/"Parameters\\PnpInterface", 0,/'
mut_glue dma-low-4gb 's/SCSI_DMA64_MINIPORT_FULL64BIT_SUPPORTED;/SCSI_DMA64_MINIPORT_SUPPORTED;/'
mut_glue no-bus-reset 's/SRB_STATUS_BUS_RESET/SRB_STATUS_ERROR/'
# StorPortPause moved out of ObReset into a function nothing calls
mut_glue pause-in-a-dead-function -e 's/^\( *\)StorPortPause(d,/\1ObStall(d,/' -e '/^static VOID ObTimer(PVOID ext);/a static void Decoy(OB_DEV *d)\n{\n    StorPortPause(d, 1);\n}'
mut_glue no-direct-read-hold 's/ob_gate_hold_srbs(/ob_gate_drop_srbs_all(/'
mut_glue pause-not-counted 's/VANS_GSTAT_PAUSE/VANS_GSTAT_BOUNCE/'
mut_glue resume-not-counted 's/VANS_GSTAT_RESUME/VANS_GSTAT_BOUNCE/'
mut_glue qpc-status-ignored 's/= StorPortQueryPerformanceCounter(/; StorPortQueryPerformanceCounter(/'
mut_glue unbounded-wait 's/ \&\& ++iters < max//'
mut_glue no-multiple-request-per-lu 's/c->MultipleRequestPerLu = TRUE;/c->MultipleRequestPerLu = FALSE;/'
mut_glue lun-depth-one 's/c->InitialLunQueueDepth = tags;/c->InitialLunQueueDepth = 1;/'
mut_glue max-ios-per-lun-one 's/c->MaxIOsPerLun = tags;/c->MaxIOsPerLun = 1;/'
mut_glue no-tagged-queuing 's/c->TaggedQueuing = TRUE;/c->TaggedQueuing = FALSE;/'
mut_glue no-timer 's/StorPortNotification(RequestTimerCall/StorPortNotification(NextRequest/'
sed -e 's/^    collect(ctx, due);$/    \/\/ collect(ctx, due);/' -e 's/^    obans_bounce_release(a);$/    obans_bounce_release(a);\n    collect(ctx, due);/' "$gate" > "$tmp/gate.h"
cmp -s "$tmp/gate.h" "$gate" && bad "self-test: gate mutation release-before-collect did not apply"
check_gate "$tmp/gate.h" >/dev/null && bad "self-test: planted release-before-collect was accepted"
check_gate "$gate" >/dev/null || bad "self-test: the gate control was refused"
mut_build kernel-line-unpinned 's# %DRVDEF% /FI# /FI#'
mut_build rdbench-line-unpinned 's# %BENCHDEF% /DUNICODE# /DUNICODE#'
mut_build default-not-read-only 's#^set "DRVDEF=/DNVME_NO_WRITE=1"#set "DRVDEF="#'
mut_build bench-default-writable 's#^set "BENCHDEF=/DNVME_NO_WRITE=1"#set "BENCHDEF="#'
mut_build gate-unguarded 's#^if defined OBANS_WGATE set "DRVDEF=#set "DRVDEF=#'
mut_build gate-with-no-write 's#^\(if defined OBANS_WGATE set "DRVDEF=\)#\1/DNVME_NO_WRITE=1 #'
mut_build release-unguarded 's#^if defined OBANS_REL set "DRVDEF=#set "DRVDEF=#'
mut_build release-with-no-write 's#^\(if defined OBANS_REL set "DRVDEF=\)#\1/DNVME_NO_WRITE=1 #'
mut_build release-from-the-environment 's#^set "OBANS_REL="#set "OBANS_REL=%OBANS_ENV_REL%"#'
mut_build release-with-a-gate 's#/DOBANS_RELEASE=1"#/DOBANS_RELEASE=1 /DOBANS_WRITE_GATE_ID=\\"x\\""#'
mut_build bench-takes-the-driver-defines 's#%BENCHDEF% /DUNICODE#%DRVDEF% /DUNICODE#'
mut_build driver-literal-define 's#/D_ARM64_ %DRVDEF% /FI#/D_ARM64_ /DNVME_NO_WRITE=1 /FI#'
mut_build gate-from-the-environment 's#^set "OBANS_WGATE="#set "OBANS_WGATE=%OBANS_ENV_GATE%"#'
mut_build inf-not-stamped 's#^if defined OBANS_WGATE powershell#rem if defined OBANS_WGATE powershell#'
mut_build second-gate-line 's#^echo obans: driver defines#set "DRVDEF=/DOBANS_WRITE_GATE_ID=\\"x\\""\necho obans: driver defines#'
check_build "$ob/build.cmd" >/dev/null || bad "self-test: the build.cmd control was refused"
check_inf "$inf" >/dev/null || bad "self-test: the INF control was refused"
check_glue "$glue" >/dev/null || bad "self-test: the glue control was refused"

[ $fail = 0 ] && echo "check_obans_inf: PASS"
exit $fail
