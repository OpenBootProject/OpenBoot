#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# Pin the S1-H2-INIT6 black-panel fix of the built agxkmd-init.sys: caps->HybridDiscrete = 1 with
# ComputeOnly kept 0 and the render/WDDM3_0 shape otherwise unchanged (read-only investigation: the
# Display-class StartDevice/failure transition blanks WinPE; agxpwr exonerated; no MCDM, no WDM, no
# INF class change). The fix is one store in wddm/agx_wddm.c agx_wddm_query_drivercaps; this check pins
# the built binary, the same idea as check_init4_ddi.sh:
#   1. header probe (fetched 26100 tree): two tiny functions are compiled to asm and the offsets/bit are
#      taken FROM THE HEADERS, not hardcoded: agx_pin_hybrid (c->HybridDiscrete = 1) gives the BOOLEAN
#      offset (strb); agx_pin_compute (c->MiscCaps.ComputeOnly = 1) gives the MiscCaps word offset and
#      the bit from its orr immediate (1<<3).
#   2. built sys (llvm-objdump): the caps function is the one storing HighestAcceptableAddress =
#      0x3ffffffffff (the UAT 42-bit output bound) right after a memset of sizeof(DXGK_DRIVERCAPS)
#      (cmp w1, #size + mov x2, #size + bl): inside it a mov #1 / strb at the HybridDiscrete offset must
#      exist; no store to the MiscCaps word may carry the ComputeOnly bit (that would be the MCDM shape);
#      the memset of the whole struct is the zero baseline that keeps ComputeOnly 0.
#   3. the Version = 0x11007 store and all 13 dxgkrnl-required DDI slots of the same binary are pinned by
#      delegating to check_init4_ddi.sh (kept as the single authority for that half).
set -u
here=$(cd "$(dirname "$0")" && pwd)
top=$(cd "$here/../.." && pwd)
rc=0
bad() { echo "check_init6_caps: FAIL: $*" >&2; rc=1; }

# --- 1. offsets and bit from the 26100 headers, via two compiled probes
root=${AGX_WDK26100_ROOT:-$top/win/gpu/agxkmd/out/wdk26100}
w26100=$(echo "$root"/Microsoft.Windows.WDK.ARM64.*/c/Include/10.0.26100.0)
s26100=$(echo "$root"/Microsoft.Windows.SDK.CPP.*/c/Include/10.0.26100.0)
cf=$root/casefix
probe=$(mktemp -d)
trap 'rm -rf "$probe"' EXIT
cat > "$probe/pin.c" <<'EOF'
#include <ntddk.h>
#include <dispmprt.h>
void agx_pin_hybrid(DXGK_DRIVERCAPS *c) { c->HybridDiscrete = 1; }
void agx_pin_compute(DXGK_DRIVERCAPS *c) { c->MiscCaps.ComputeOnly = 1; }
void agx_pin_size(DXGK_DRIVERCAPS *c) { RtlZeroMemory(c, sizeof(*c)); }
EOF
hbyb="" moff="" cbit="" csz=""
if [ -f "$w26100/shared/d3dkmddi.h" ] && command -v clang > /dev/null && command -v python3 > /dev/null; then
    clang --target=aarch64-pc-windows-msvc -fms-extensions -fms-compatibility -S -O1 -o "$probe/pin.asm" \
        -Wno-invalid-token-paste -Wno-nonportable-include-path -Wno-ignored-attributes \
        -D_ARM64_ -D_KERNEL_MODE \
        -DDXGKDDI_INTERFACE_VERSION=DXGKDDI_INTERFACE_VERSION_WDDM3_2 \
        -isystem "$w26100/km" -isystem "$w26100/km/crt" -isystem "$w26100/shared" -isystem "$s26100/shared" -isystem "$cf" \
        "$probe/pin.c" 2> "$probe/err" || bad "caps offset probe did not compile: $(head -n3 "$probe/err")"
    if [ "$rc" = 0 ]; then
        read -r hbyb moff cbit csz <<EOF2
$(ASM=$probe/pin.asm python3 - <<'EOF'
import os, re, math
asm = open(os.environ['ASM'], errors='replace').read()
hy = re.search(r'agx_pin_hybrid:.*?strb\s+w\d+, \[x0, #(\d+)\]', asm, re.S)
co = re.search(r'agx_pin_compute:.*?(?:ldr|str)\s+w\d+, \[x0, #(\d+)\].*?orr\s+w\d+, w\d+, #0x([0-9a-f]+)', asm, re.S)
if not hy or not co:
    print(''); raise SystemExit
off, imm = int(hy.group(1)), int(co.group(2), 16)
sz = re.search(r'agx_pin_size:.*?mov\s+w2, #(\d+)', asm, re.S)
print(off, int(co.group(1), 10) if co.group(1).isdigit() else -1,
      int(math.log2(imm)) if imm & (imm - 1) == 0 and imm else -1,
      int(sz.group(1)) if sz else -1)
EOF
)
EOF2
        case "$hbyb$moff$cbit$csz" in *[!0-9]*|'') bad "could not derive HybridDiscrete offset / MiscCaps offset / bit / sizeof from the probe asm" ;;
        esac
    fi
    [ "$rc" = 0 ] && echo "check_init6_caps: 26100 headers give HybridDiscrete +$hbyb, MiscCaps +$moff, ComputeOnly bit $cbit, sizeof 0x$(printf %x "$csz")"
else
    echo "check_init6_caps: skipped (no fetched 26100 headers, clang or python3; tools/win/fetch-wdk26100.sh fills win/gpu/agxkmd/out/wdk26100), as check_init3_target / check_init4_ddi do"; exit 0
fi

# --- 2. the built sys: HybridDiscrete = 1 stored, the ComputeOnly bit never set, the struct zeroed
sys=$top/win/gpu/agxkmd/out/agxkmd-init.sys
if [ "$rc" = 0 ] && [ -f "$sys" ] && command -v llvm-objdump > /dev/null; then
    dis=$probe/caps.asm
    llvm-objdump -d --no-show-raw-insn "$sys" > "$dis" 2>/dev/null
    HBYB=$hbyb MOFF=$moff CBIT=$cbit CSZ=$csz DIS=$dis python3 - <<'EOF' || bad "agxkmd-init.sys caps do not store HybridDiscrete=1 / keep ComputeOnly=0"
import os, re, sys
hbyb, moff, cbit = int(os.environ['HBYB']), int(os.environ['MOFF']), int(os.environ['CBIT'])
csz = int(os.environ['CSZ'])
szh = format(csz, 'x')
lines = open(os.environ['DIS'], errors='replace').read().splitlines()
# the caps function: the 0x3ffffffffff store whose window also has the sizeof-struct memset
anchor = None
for i, l in enumerate(lines):
    if not re.search(r'mov\s+x\d+, #0x3ffffffffff\b', l):
        continue
    win = '\n'.join(lines[max(0, i - 16):i + 24])
    if re.search(r'mov\s+x2, #0x' + szh + r'\b', win) and re.search(r'\bbl\s+', win) and re.search(r'cmp\s+w1, #0x' + szh + r'\b', win):
        anchor = i
        break
if anchor is None:
    print('agx_wddm_query_drivercaps not found (no 0x3ffffffffff store with the 0x250 memset)'); sys.exit(1)
body = lines[max(0, anchor - 20):anchor + 40]
text = '\n'.join(body)
# HybridDiscrete = 1: a byte store of an immediate 1 at the header-derived offset; the register must match
hybrid = None
for i, l in enumerate(body):
    m = re.search(r'strb\s+(w\d+), \[x\d+, #0x%x\]' % hbyb, l)
    if not m:
        continue
    for p in body[max(0, i - 4):i]:
        mm = re.search(r'mov\s+(w\d+), #0x1\b', p)
        if mm and mm.group(1) == m.group(1):
            hybrid = l.strip()
if not hybrid:
    print('no mov #1 / strb at the HybridDiscrete offset (+0x%x): HybridDiscrete is not stored as 1' % hbyb); sys.exit(1)
# ComputeOnly: the struct is zeroed wholesale (memset 0x250) and no store to the MiscCaps word sets the bit
if not (re.search(r'mov\s+x2, #0x' + szh + r'\b', text) and re.search(r'\bbl\s+', text)):
    print('the caps struct is not zeroed with its sizeof memset: the ComputeOnly = 0 baseline is gone'); sys.exit(1)
for i, l in enumerate(body):
    m = re.search(r'str\s+(w\d+), \[x\d+, #0x%x\]' % moff, l)
    if not m:
        continue
    for p in body[max(0, i - 5):i]:
        mm = re.search(r'mov\s+%s, #0x([0-9a-f]+)\b' % m.group(1), p)
        if mm and (int(mm.group(1), 16) & (1 << cbit)):
            print('a MiscCaps store sets the ComputeOnly bit (the MCDM shape): %s' % l.strip()); sys.exit(1)
print('check_init6_caps: QueryDriverCaps stores HybridDiscrete=1 (+0x%x), ComputeOnly bit %d stays 0 (MiscCaps +0x%x, memset 0x250)'
      % (hbyb, cbit, moff))
EOF
else
    [ "$rc" != 0 ] || { echo "check_init6_caps: skipped (no built $sys or llvm-objdump: win/gpu/agxkmd/out is a build product, not in the repository)"; exit 0; }
fi

# --- 3. Version = 0x11007 and the 13 required DDI slots of the same binary (single authority)
if [ "$rc" = 0 ]; then
    bash "$here/check_init4_ddi.sh" > "$probe/ddi.log" 2>&1 || { cat "$probe/ddi.log" >&2; bad "check_init4_ddi (Version/13 slots) failed"; }
    grep -q "DriverEntry stores all 13 required DDI slots" "$probe/ddi.log" || bad "check_init4_ddi did not pin the 13 slots"
fi

[ "$rc" = 0 ] && echo "check_init6_caps: ok (HybridDiscrete=1, ComputeOnly=0, Version=0x11007, 13 DDI slots)"
exit "$rc"
