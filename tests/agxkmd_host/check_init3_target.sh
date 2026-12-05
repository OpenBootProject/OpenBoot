#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# Pin the H2-INIT3 (agxkmd-init) target DDI version for the 26100 WinPE the GPU S1 runs boot.
# Evidence (2026-11-16):
#   - the 26100 headers (NuGet Microsoft.Windows.WDK.ARM64 / SDK.CPP 10.0.26100.1591) define
#     DXGKDDI_INTERFACE_VERSION_WDDM3_2 = 0x11007, the 28000 headers 0x11008; WDDM3_0 = 0xF003 in both;
#   - the 28000 and the 26100 displib DxgkInitialize client checks accept the official list and
#     >= their own WDDM3_2, so the 28000 displib REJECTS 0x11007: the init build must use the 26100
#     headers + 26100 displib (win/gpu/agxkmd/build.cmd init block, staged from tools/win/fetch-wdk26100.sh);
#   - the gpu-s1-h2-init2 run failed DriverEntry with 0xC0000059 on a 0xF003 claim while the inbox
#     BasicRender.sys on the same 26100 boot.wim writes init.Version = 0x11007 and loads.
# This check always pins the build define and the staging paths in build.cmd; when the fetched header
# cache is present it also compiles probes that static-assert the numeric values and the
# DRIVER_INITIALIZATION_DATA layout; when a built obj/agxkmd-init.sys is present it disassembles
# DriverEntry and requires the stored Version to be 0x11007 (immediate or literal-pool form) and
# not the old WDDM3_0 0xF003 or the WDK28000-only 0x11008.
set -u
here=$(cd "$(dirname "$0")" && pwd)
top=$(cd "$here/../.." && pwd)
bc=$top/win/gpu/agxkmd/build.cmd
rc=0
bad() { echo "check_init3_target: FAIL: $*" >&2; rc=1; }

# --- 1. build.cmd: the init block pins the 26100 target, the normal build keeps WDDM3_0 on the EWDK headers
[ -f "$bc" ] || bad "$bc missing"
body=$(tr -d '\r' < "$bc" | grep -v -iE '^[[:space:]]*rem( |$)')
printf '%s\n' "$body" | grep -q 'agxkmd-init' || bad "build.cmd has no agxkmd-init block"
# the init cl line pins WDDM3_2 and never WDDM3_0
initline=$(printf '%s\n' "$body" | grep -E '/DAGX_INIT_PROBE=1' | head -n1)
[ -n "$initline" ] || bad "no AGX_INIT_PROBE cl line"
printf '%s\n' "$initline" | grep -q '/DDXGKDDI_INTERFACE_VERSION=DXGKDDI_INTERFACE_VERSION_WDDM3_2' \
    || bad "init cl line does not define DXGKDDI_INTERFACE_VERSION_WDDM3_2"
printf '%s\n' "$initline" | grep -q 'WDDM3_0' && bad "init cl line still defines WDDM3_0"
# ... against the 26100 headers and the 26100 displib, staged at C:\build\wdk26100
printf '%s\n' "$body" | grep -q 'C:\\build\\wdk26100\\Include\\10.0.26100.0' || bad "init block does not use the 26100 include root"
printf '%s\n' "$body" | grep -q 'C:\\build\\wdk26100\\Lib\\10.0.26100.0\\km\\arm64' || bad "init block does not use the 26100 lib root"
initlink=$(printf '%s\n' "$body" | grep -E '/libpath:"%WDK26100LIB%"' | head -n1)
[ -n "$initlink" ] || bad "init link line does not use the 26100 lib root"
printf '%s\n' "$initlink" | grep -q 'displib\.lib' || bad "init link does not link displib"
printf '%s\n' "$body" | grep -q 'if not exist "%WDK26100%\\shared\\d3dkmddi.h"' || bad "init block does not fail loudly without the 26100 staging"
# the normal build line is untouched (WDDM3_0 on the EWDK headers)
normline=$(printf '%s\n' "$body" | grep -E '/D_ARM64_' | grep -v 'AGX_INIT_PROBE' | head -n1)
printf '%s\n' "$normline" | grep -q '/DDXGKDDI_INTERFACE_VERSION=DXGKDDI_INTERFACE_VERSION_WDDM3_0' \
    || bad "normal cl line no longer defines WDDM3_0"

# --- 2. header pins: compile static-assert probes against the fetched NuGet header trees
root=${AGX_WDK26100_ROOT:-$top/win/gpu/agxkmd/out/wdk26100}
w26100=$(echo "$root"/Microsoft.Windows.WDK.ARM64.*/c/Include/10.0.26100.0)
s26100=$(echo "$root"/Microsoft.Windows.SDK.CPP.*/c/Include/10.0.26100.0)
cf=$root/casefix
probe=$(mktemp -d)
trap 'rm -rf "$probe"' EXIT
cat > "$probe/pin.c" <<'EOF'
#include <ntddk.h>
#include <dispmprt.h>
#include <d3dkmddi.h>
_Static_assert(DXGKDDI_INTERFACE_VERSION_WDDM3_0 == 0xF003, "WDDM3_0 must be 0xF003 in both header lines");
#if AGX_EXPECT_WDDM32 == 0x11007
_Static_assert(DXGKDDI_INTERFACE_VERSION_WDDM3_2 == 0x11007, "26100 WDDM3_2 must be 0x11007");
_Static_assert(DXGKDDI_INTERFACE_VERSION == 0x11007, "init target version must be 26100 WDDM3_2 (0x11007)");
_Static_assert(sizeof(DRIVER_INITIALIZATION_DATA) == 0x608, "26100 WDDM3_2 DRIVER_INITIALIZATION_DATA must be 0x608 bytes");
#else
_Static_assert(DXGKDDI_INTERFACE_VERSION_WDDM3_2 == AGX_EXPECT_WDDM32, "header line mismatch");
#endif
EOF
clang_bin=$(command -v clang || true)
if [ -f "$w26100/shared/d3dkmddi.h" ] && [ -n "$clang_bin" ]; then
    "$clang_bin" --target=aarch64-pc-windows-msvc -fms-extensions -fms-compatibility -fsyntax-only \
        -Wno-invalid-token-paste -Wno-nonportable-include-path -Wno-ignored-attributes \
        -Wno-void-pointer-to-int-cast -Wno-int-to-void-pointer-cast \
        -D_ARM64_ -D_KERNEL_MODE -DAGX_EXPECT_WDDM32=0x11007 \
        -DDXGKDDI_INTERFACE_VERSION=DXGKDDI_INTERFACE_VERSION_WDDM3_2 \
        -isystem "$w26100/km" -isystem "$w26100/km/crt" -isystem "$w26100/shared" -isystem "$s26100/shared" -isystem "$cf" \
        "$probe/pin.c" 2> "$probe/err" || bad "26100 header pin probe did not compile: $(head -n3 "$probe/err")"
    [ "$rc" = 0 ] && echo "check_init3_target: 26100 headers pin WDDM3_2 = 0x11007, sizeof(init) = 0x608"
else
    echo "check_init3_target: 26100 header probe skipped (no fetched cache or no clang)"
fi
# reject an accidental WDK28000-only value as the init target: when the 28000 tree is present, pin its difference
root28=${AGX_WDK_ROOT:-/tmp/scratch/agxkmd-wdk/x}
w28=$(echo "$root28"/Microsoft.Windows.WDK.ARM64*/c/Include/10.0.28000.0)
s28=$(echo "$root28"/Microsoft.Windows.SDK.CPP*/c/Include/10.0.28000.0)
if [ -f "$w28/shared/d3dkmddi.h" ] && [ -n "$clang_bin" ]; then
    "$clang_bin" --target=aarch64-pc-windows-msvc -fms-extensions -fms-compatibility -fsyntax-only \
        -Wno-invalid-token-paste -Wno-nonportable-include-path -Wno-ignored-attributes \
        -Wno-void-pointer-to-int-cast -Wno-int-to-void-pointer-cast \
        -D_ARM64_ -D_KERNEL_MODE -DAGX_EXPECT_WDDM32=0x11008 \
        -DDXGKDDI_INTERFACE_VERSION=DXGKDDI_INTERFACE_VERSION_WDDM3_2 \
        -isystem "$w28/km" -isystem "$w28/km/crt" -isystem "$w28/shared" -isystem "$s28/shared" \
        "$probe/pin.c" 2> "$probe/err28" || bad "28000 header probe did not compile: $(head -n3 "$probe/err28")"
    [ "$rc" = 0 ] && echo "check_init3_target: 28000 headers confirmed at WDDM3_2 = 0x11008 (not the 26100 init target)"
fi

# --- 3. built binary pin: DriverEntry must store 0x11007, never 0xF003 (old init) or 0x11008 (WDK28000-only)
sys=$top/win/gpu/agxkmd/out/agxkmd-init.sys
if [ -f "$sys" ] && command -v llvm-objdump > /dev/null && command -v python3 > /dev/null; then
    dis=$probe/init.asm
    llvm-objdump -d --no-show-raw-insn "$sys" > "$dis" 2>/dev/null
    SYS=$sys DIS=$dis python3 - <<'EOF' || bad "agxkmd-init.sys DriverEntry does not store init.Version = 0x11007"
import re, struct, subprocess, sys
sysf, disf = __import__('os').environ['SYS'], __import__('os').environ['DIS']
ep = None
for line in subprocess.run(['llvm-objdump', '-p', sysf], capture_output=True, text=True).stdout.splitlines():
    m = re.search(r'AddressOfEntryPoint\s+([0-9a-f]+)', line)
    if m: ep = int(m.group(1), 16)
img = None
for line in subprocess.run(['llvm-objdump', '-p', sysf], capture_output=True, text=True).stdout.splitlines():
    m = re.search(r'ImageBase\s+([0-9a-f]+)', line)
    if m: img = int(m.group(1), 16)
entry = img + ep
lines = open(disf, errors='replace').read().splitlines()
start = next((i for i, l in enumerate(lines) if l.startswith('%x:' % entry)), None)
if start is None:
    print('DriverEntry not found in disassembly'); sys.exit(1)
win = '\n'.join(lines[start:start + 80])
# literal-pool lookup: map the PE sections for file offsets
d = open(sysf, 'rb').read()
pe = struct.unpack('<I', d[0x3c:0x40])[0]
nsec = struct.unpack('<H', d[pe + 6:pe + 8])[0]
so = pe + 24 + struct.unpack('<H', d[pe + 20:pe + 22])[0]
secs = []
for i in range(nsec):
    b = so + 40 * i
    vsize, vaddr, size, raw = struct.unpack('<IIII', d[b + 8:b + 24])
    secs.append((vaddr, size, raw))
def lit(addr):
    for vaddr, size, raw in secs:
        if vaddr <= addr < vaddr + size:
            o = raw + (addr - vaddr)
            return struct.unpack('<I', d[o:o + 4])[0]
    return None
ok = False
bad = False
# constant materialization: mov wN,#imm / movz + movk wN,#imm(lsl #16)
val = {}
for l in win.splitlines():
    m = re.search(r'\b(movk?)\s+w(\d+), #0x([0-9a-f]+)(?:, lsl #(16|12|8))?', l)
    if m:
        is_movk = m.group(1) == 'movk'
        reg = int(m.group(2)); imm = int(m.group(3), 16); sh = m.group(4)
        shift = {'16': 16, '12': 12, '8': 8}.get(sh, 0)
        if is_movk or (reg in val and shift):
            val[reg] = (val.get(reg, 0) & ~(0xFFFF << shift)) | (imm << shift)
        else:
            val[reg] = imm << shift
    m = re.search(r'str\s+w(\d+), \[sp', l)
    if m and val.get(int(m.group(1))) == 0x11007:
        ok = True
    for v in val.values():
        if v in (0xF003, 0x11008):
            bad = True
if re.search(r'#0xf003\b|#0x11008\b', win):
    bad = True
for m in re.finditer(r'ldr\s+w\d+, (0x[0-9a-f]+)', win):
    v = lit(int(m.group(1), 16))
    if v == 0x11007:
        ok = True
    if v in (0xF003, 0x11008):
        bad = True
if bad:
    print('DriverEntry still stores 0xF003 or 0x11008'); sys.exit(1)
if not ok:
    print('no 0x11007 immediate or literal in the DriverEntry window'); sys.exit(1)
print('agxkmd-init.sys DriverEntry stores init.Version = 0x11007')
EOF
else
    echo "check_init3_target: built-binary pin skipped (no obj/agxkmd-init.sys, llvm-objdump or python3)"
fi

[ "$rc" = 0 ] && echo "check_init3_target: ok"
exit "$rc"
