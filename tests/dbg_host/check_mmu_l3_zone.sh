#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# The EL2 map of DRAM is built with the 16 KiB-page zone that covers iBoot's SMP-RO pages (mmu_pt.h, test_mmu_xn): memory.c computes the zone's end from the
# image, the BootArgs page and top_of_kernel_data, sets it, and only then builds the DRAM map. A build that drops the call or moves it behind the map would
# give the debug core a 32 MiB block over the CTRR boundary again (hardware run tadfu-p1: no sideload window page below 0x10008000000 was writable).
# Usage: check_mmu_l3_zone.sh [src dir]
set -u
here=$(cd "$(dirname "$0")" && pwd)
src=${1:-$here/../../openboot/src}
mem=$src/memory.c
rc=0

fail() { echo "check_mmu_l3_zone: $1" >&2; rc=1; }

[ -f "$mem" ] || { echo "check_mmu_l3_zone: no $mem" >&2; exit 1; }
zone=$(grep -n 'mmu_pt_l3_zone_end(' "$mem" | head -1 | cut -d: -f1)
set_=$(grep -n 'mmu_pt_set_l3_zone(' "$mem" | head -1 | cut -d: -f1)
build=$(grep -n 'mmu_pt_build_ram(' "$mem" | head -1 | cut -d: -f1)
[ -n "$zone" ] || fail "memory.c does not compute the zone (mmu_pt_l3_zone_end)"
[ -n "$set_" ] || fail "memory.c does not set the zone (mmu_pt_set_l3_zone)"
[ -n "$build" ] || fail "memory.c does not build the DRAM map (mmu_pt_build_ram)"
if [ -n "$zone" ] && [ -n "$set_" ] && [ -n "$build" ]; then
    { [ "$zone" -le "$set_" ] && [ "$set_" -lt "$build" ]; } || fail "the zone is set at line $set_ (computed at $zone), not before the DRAM map at line $build"
    grep -q 'mmu_pt_l3_zone_end([^;]*boot_args_addr[^;]*top_of_kernel_data' "$mem" || fail "the zone's end is not computed from the BootArgs page and top_of_kernel_data"
fi
grep -q 'mmu_pt_l3_end' "$src/mmu_pt.c" || fail "mmu_pt.c's mmu_map does not use the zone"
[ "$rc" -eq 0 ] && echo "check_mmu_l3_zone: memory.c sets the zone from the image, the BootArgs page and top_of_kernel_data before the DRAM map"
exit $rc
