#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# The vGIC IPA of the GPU device surface, validated where its three sources of truth live:
#   EL2:   el2_vgic.h EL2_VGIC_GICD_BASE (the synthetic window stage 2 must leave unmapped)
#   MADT:  Madt.c OPENBOOT_VGIC_GICD_BASE default (what Windows is told) and test_madt.c's expected default
#   room:  the M5 DRAM end (tests/dbg_host/j716s_layout.h M5_DRAM_END, = /chosen dram-base + dram-size; everything at or above it stays in EL2), the vxhci/CPPC neighbour
#          windows (same pattern, no overlap with the largest possible GICR range), and the 2026-11-04
#          runtime ADT carveout capture (tests/dbg_host/j716s_carveouts.h: no reserved range may cover it).
# All numbers are parsed from the sources, none is restated here.
set -u
root=$(cd "$(dirname "$0")/../.." && pwd)
fail=0
ok() { eval "$2" || { echo "check_agx_vgic_ipa: $1"; fail=1; }; }

hex() { grep -E "^#define $2" "$root/$1" | sed 's/.*0x\([0-9a-fA-F]*\).*/\1/' | tr 'a-f' 'A-F'; }

gicd=$(hex openboot/src/el2_vgic.h EL2_VGIC_GICD_BASE)
gicd_size=$(hex openboot/src/el2_vgic.h EL2_VGIC_GICD_SIZE)
gicr_frame=$(hex openboot/src/vgic.h VGIC_GICR_FRAME_SIZE)
max_cpus_dec=$(grep -E "^#define VGIC_MAX_CPUS" "$root/openboot/src/vgic.h" | awk '{print $3}')
s2_dram_end=$(hex tests/dbg_host/j716s_layout.h M5_DRAM_END)
s2_dram_base=$(hex tests/dbg_host/j716s_layout.h M5_DRAM_BASE)
madt_default=$(sed -n '/#ifndef OPENBOOT_VGIC_GICD_BASE/,/#endif/p' "$root/uefi/OpenBootPkg/Drivers/OpenBootAcpiDxe/Madt.c" | grep 'define OPENBOOT_VGIC_GICD_BASE' | sed 's/.*0x\([0-9a-fA-F]*\).*/\1/' | tr 'a-f' 'A-F')
madt_test_default=$(sed -n '/#ifndef EXPECT_GICD_BASE/,/#endif/p' "$root/uefi/tests/test_madt.c" | grep 'define EXPECT_GICD_BASE' | sed 's/.*0x\([0-9a-fA-F]*\).*/\1/' | tr 'a-f' 'A-F')
vxhci=$(hex openboot/src/vxhci_regs.h VXHCI_BASE)
vxhci_size=$(hex openboot/src/vxhci_regs.h VXHCI_SIZE)
cppc=$(hex openboot/src/cppc_model.h CPPC_WIN_BASE)
cppc_size=$(grep -E "^#define CPPC_WIN_SIZE" "$root/openboot/src/cppc_model.h" | awk '{print $3}')

ok 'EL2_VGIC_GICD_BASE parses' '[ -n "$gicd" ]'
ok 'the MADT default equals the EL2 window' '[ "$madt_default" = "$gicd" ]'
ok 'the MADT host test expects the same default' '[ "$madt_test_default" = "$gicd" ]'
ok 'the vGIC window starts at or above the stage-2 DRAM end (every access translation-faults to EL2)' \
   "[ \$((16#$gicd)) -ge \$((16#$s2_dram_end)) ]"

# the largest possible emulator image: GICD frame + one GICR frame per vCPU the model supports
window_end=$((16#$gicd + 16#$gicd_size + max_cpus_dec * 16#$gicr_frame))
ok 'the largest emulator window stays below the vxhci window' "[ $window_end -le \$((16#$vxhci)) ]"
ok 'the largest emulator window stays below the CPPC window' "[ $window_end -le \$((16#$cppc)) ]"

# the reserved ranges: the 2026-11-04 runtime ADT carveout capture must not cover the window, and the
# window must not sit inside the DRAM span stage 2 maps (a GIC access on real MMIO would be silent corruption)
python3 - "$root" "$gicd" "$window_end" "$s2_dram_base" "$s2_dram_end" <<'EOF'
import re, sys
root, gicd, end = sys.argv[1], int(sys.argv[2], 16), int(sys.argv[3])
dram_base, dram_end = int(sys.argv[4], 16), int(sys.argv[5], 16)
text = open(root + '/tests/dbg_host/j716s_carveouts.h').read()
def u64(s):
    return int(s.replace('ULL', ''), 16)

pairs = [(u64(b), u64(s)) for b, s in re.findall(r'\{(0x[0-9a-fA-F]+ULL), (0x[0-9a-fA-F]+ULL)\}', text)]
assert pairs, 'no carveout records parsed'
bad = [(b, s) for b, s in pairs if b < end and gicd < b + s]
if bad:
    print('check_agx_vgic_ipa: carveout overlap:', [(hex(b), hex(s)) for b, s in bad])
    sys.exit(1)
if not gicd >= dram_end:
    print('check_agx_vgic_ipa: the window starts inside the stage-2 DRAM span')
    sys.exit(1)
top = max(b + s for b, s in pairs)
print(f'check_agx_vgic_ipa: {len(pairs)} carveouts parsed, top 0x{top:x}, window 0x{gicd:x}..0x{end:x}: clear')
EOF
[ $? -eq 0 ] || fail=1

[ "$fail" -eq 0 ] || exit 1
echo "check_agx_vgic_ipa: PASS (GICD 0x$gicd, MADT default matches, stage-2 unmapped, $max_cpus_dec-vCPU window ends 0x$(printf %X $window_end), clear of vxhci 0x$vxhci and CPPC 0x$cppc)"
