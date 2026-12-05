#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# Pin the S1-H2-INIT4 dxgkrnl required-DDI fills of the agxkmd-init binary.
# Why (2026-11-16): dxgkrnl's render-adapter
# required-DDI validator vendor function returns 0xC0000059 for any NULL required slot
# (static analysis ./scratch/out/dxgkrnl-sites.c:267-757, each slot named by a WdLog
# "DxgkDdiXxx is required" line); the INIT3 run failed DriverEntry with exactly that. The fills are
# wddm/agx_wddm.c's AgxDdi{CalibrateGpuClock,FormatHistoryBuffer,GetNodeMetadata,
# QueryDependentEngineGroup,QueryEngineStatus,ResetEngine,SetStablePowerState,SetVirtualMachineData,
# CancelCommand,ControlInterrupt,DispatchIoRequest,NotifyAcpiEvent,RenderKm} (text-contract guards:
# tests/agxkmd_host/test_ddi_stubs.c). This check pins the two things text cannot:
#   1. the 26100 DRIVER_INITIALIZATION_DATA layout: a header probe static-asserts each required
#      field offset (compiled 26100 layout /tmp/kernel-init-layout.txt: DispatchIoRequest +0x28,
#      NotifyAcpiEvent +0x60, ControlInterrupt +0x180, RenderKm +0x220, QueryDependentEngineGroup
#      +0x240, QueryEngineStatus +0x248, ResetEngine +0x250, CancelCommand +0x270, GetNodeMetadata
#      +0x298, CalibrateGpuClock +0x2b8, FormatHistoryBuffer +0x2c0, SetStablePowerState +0x330,
#      SetVirtualMachineData +0x450, sizeof 0x608);
#   2. the built obj/agxkmd-init.sys DriverEntry: disassembled, anchored on the init.Version =
#      0x11007 store (base register + offset 0), every required offset must receive a str (or be
#      covered by an stp pair) - i.e. no required slot is left NULL.
set -u
here=$(cd "$(dirname "$0")" && pwd)
top=$(cd "$here/../.." && pwd)
rc=0
bad() { echo "check_init4_ddi: FAIL: $*" >&2; rc=1; }

# --- 1. layout pin: compile static-assert probes against the fetched 26100 header tree
root=${AGX_WDK26100_ROOT:-$top/win/gpu/agxkmd/out/wdk26100}
w26100=$(echo "$root"/Microsoft.Windows.WDK.ARM64.*/c/Include/10.0.26100.0)
s26100=$(echo "$root"/Microsoft.Windows.SDK.CPP.*/c/Include/10.0.26100.0)
cf=$root/casefix
probe=$(mktemp -d)
trap 'rm -rf "$probe"' EXIT
cat > "$probe/pin.c" <<'EOF'
#include <ntddk.h>
#include <dispmprt.h>
#include <stddef.h>
_Static_assert(sizeof(DRIVER_INITIALIZATION_DATA) == 0x608, "26100 WDDM3_2 DRIVER_INITIALIZATION_DATA must be 0x608 bytes");
_Static_assert(offsetof(DRIVER_INITIALIZATION_DATA, DxgkDdiDispatchIoRequest) == 0x028, "DispatchIoRequest offset");
_Static_assert(offsetof(DRIVER_INITIALIZATION_DATA, DxgkDdiNotifyAcpiEvent) == 0x060, "NotifyAcpiEvent offset");
_Static_assert(offsetof(DRIVER_INITIALIZATION_DATA, DxgkDdiControlInterrupt) == 0x180, "ControlInterrupt offset");
_Static_assert(offsetof(DRIVER_INITIALIZATION_DATA, DxgkDdiRenderKm) == 0x220, "RenderKm offset");
_Static_assert(offsetof(DRIVER_INITIALIZATION_DATA, DxgkDdiQueryDependentEngineGroup) == 0x240, "QueryDependentEngineGroup offset");
_Static_assert(offsetof(DRIVER_INITIALIZATION_DATA, DxgkDdiQueryEngineStatus) == 0x248, "QueryEngineStatus offset");
_Static_assert(offsetof(DRIVER_INITIALIZATION_DATA, DxgkDdiResetEngine) == 0x250, "ResetEngine offset");
_Static_assert(offsetof(DRIVER_INITIALIZATION_DATA, DxgkDdiCancelCommand) == 0x270, "CancelCommand offset");
_Static_assert(offsetof(DRIVER_INITIALIZATION_DATA, DxgkDdiGetNodeMetadata) == 0x298, "GetNodeMetadata offset");
_Static_assert(offsetof(DRIVER_INITIALIZATION_DATA, DxgkDdiCalibrateGpuClock) == 0x2b8, "CalibrateGpuClock offset");
_Static_assert(offsetof(DRIVER_INITIALIZATION_DATA, DxgkDdiFormatHistoryBuffer) == 0x2c0, "FormatHistoryBuffer offset");
_Static_assert(offsetof(DRIVER_INITIALIZATION_DATA, DxgkDdiSetStablePowerState) == 0x330, "SetStablePowerState offset");
_Static_assert(offsetof(DRIVER_INITIALIZATION_DATA, DxgkDdiSetVirtualMachineData) == 0x450, "SetVirtualMachineData offset");
EOF
clang_bin=$(command -v clang || true)
if [ -f "$w26100/shared/d3dkmddi.h" ] && [ -n "$clang_bin" ]; then
    "$clang_bin" --target=aarch64-pc-windows-msvc -fms-extensions -fms-compatibility -fsyntax-only \
        -Wno-invalid-token-paste -Wno-nonportable-include-path -Wno-ignored-attributes \
        -Wno-void-pointer-to-int-cast -Wno-int-to-void-pointer-cast \
        -D_ARM64_ -D_KERNEL_MODE \
        -DDXGKDDI_INTERFACE_VERSION=DXGKDDI_INTERFACE_VERSION_WDDM3_2 \
        -isystem "$w26100/km" -isystem "$w26100/km/crt" -isystem "$w26100/shared" -isystem "$s26100/shared" -isystem "$cf" \
        "$probe/pin.c" 2> "$probe/err" || bad "26100 layout probe did not compile: $(head -n3 "$probe/err")"
    [ "$rc" = 0 ] && echo "check_init4_ddi: 26100 layout pins the 13 required DDI offsets, sizeof(init) = 0x608"
else
    echo "check_init4_ddi: 26100 layout probe skipped (no fetched cache or no clang)"
fi

# --- 2. built binary pin: DriverEntry must store a non-NULL pointer at every required offset
sys=$top/win/gpu/agxkmd/out/agxkmd-init.sys
if [ -f "$sys" ] && command -v llvm-objdump > /dev/null && command -v python3 > /dev/null; then
    dis=$probe/init.asm
    llvm-objdump -d --no-show-raw-insn "$sys" > "$dis" 2>/dev/null
    SYS=$sys DIS=$dis python3 - <<'EOF' || bad "agxkmd-init.sys DriverEntry does not fill every dxgkrnl-required DDI slot"
import os, re, struct, subprocess, sys
sysf, disf = os.environ['SYS'], os.environ['DIS']
out = subprocess.run(['llvm-objdump', '-p', sysf], capture_output=True, text=True).stdout
ep = img = None
for line in out.splitlines():
    m = re.search(r'AddressOfEntryPoint\s+([0-9a-f]+)', line)
    if m: ep = int(m.group(1), 16)
    m = re.search(r'ImageBase\s+([0-9a-f]+)', line)
    if m: img = int(m.group(1), 16)
if ep is None or img is None:
    print('DriverEntry address not found'); sys.exit(1)
entry = img + ep
lines = open(disf, errors='replace').read().splitlines()
start = next((i for i, l in enumerate(lines) if l.startswith('%x:' % entry)), None)
if start is None:
    print('DriverEntry not found in disassembly'); sys.exit(1)
win = lines[start:start + 600]
text = '\n'.join(win)
# the init struct base is anchored by the init.Version = 0x11007 store:
#   mov w8,#0x10000; movk w8,#0x1007; str w8,[base,#0]
if not re.search(r'mov\s+w\d+, #0x10000', text) or not re.search(r'movk\s+w\d+, #0x1007', text):
    print('DriverEntry no longer stores init.Version = 0x11007'); sys.exit(1)
m = re.search(r'movk\s+w\d+, #0x1007\n(?:.*\n){0,4}?.*str\s+w\d+, \[sp(?:, #0x0?)?\]', text)
if not m:
    print('cannot anchor the DRIVER_INITIALIZATION_DATA base register'); sys.exit(1)
# the compiler sometimes derives aliased bases and reuses them (add x17, sp, #0x240; stp ..., [x17]
# ... add x17, sp, #0x2b8; stp ..., [x17]), so the window is walked in order and each register's
# current alias is resolved at the store
covered = set()
alias = {}
for lm in re.finditer(r'^\s*[0-9a-f]+:\s+(\S+.*)$', text, re.M):
    line = lm.group(1)
    am = re.match(r'add\s+(x\d+), sp, #0x([0-9a-f]+)$', line)
    if am:
        alias[am.group(1)] = int(am.group(2), 16)
        continue
    mm = re.match(r'mov\s+(x\d+), sp$', line)
    if mm:
        alias[mm.group(1)] = 0
        continue
    sm = re.match(r'(str\s+x\d+|stp\s+x\d+, x\d+), \[(sp|x\d+)(?:, #0x([0-9a-f]+))?\]', line)
    if not sm:
        continue
    base = sm.group(2)
    if base != 'sp' and base not in alias:
        continue
    off = alias.get(base, 0) + int(sm.group(3) or '0', 16)
    if sm.group(1).startswith('stp'):
        covered.add(off); covered.add(off + 8)
    else:
        covered.add(off)
required = {
    0x028: 'DxgkDdiDispatchIoRequest', 0x060: 'DxgkDdiNotifyAcpiEvent',
    0x180: 'DxgkDdiControlInterrupt', 0x220: 'DxgkDdiRenderKm',
    0x240: 'DxgkDdiQueryDependentEngineGroup', 0x248: 'DxgkDdiQueryEngineStatus',
    0x250: 'DxgkDdiResetEngine', 0x270: 'DxgkDdiCancelCommand',
    0x298: 'DxgkDdiGetNodeMetadata', 0x2b8: 'DxgkDdiCalibrateGpuClock',
    0x2c0: 'DxgkDdiFormatHistoryBuffer', 0x330: 'DxgkDdiSetStablePowerState',
    0x450: 'DxgkDdiSetVirtualMachineData',
}
missing = [f'{n} (+{o:#x})' for o, n in required.items() if o not in covered]
if missing:
    print('DriverEntry leaves required DDI slots NULL: ' + ', '.join(missing)); sys.exit(1)
print('check_init4_ddi: DriverEntry stores all %d required DDI slots' % len(required))
EOF
else
    echo "check_init4_ddi: built-binary probe skipped (no obj/agxkmd-init.sys, llvm-objdump or python3)"
fi

exit "$rc"
