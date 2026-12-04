#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# Every EL2 mapping of device or non-cacheable memory (MMIO, pmap-io ranges, the framebuffer, smp_shared, the 0xc0.. MMIO views) is
# execute-never: its call in the firmware names PERM_RW or PERM_RW_EL0 (PXN and UXN), never an executable permission. The one place
# DRAM gets its permission is mmu_pt.c (test_mmu_xn). Usage: check_el2_xn.sh [src dir]
set -u
here=$(cd "$(dirname "$0")" && pwd)
src=${1:-$here/../../openboot/src}
# shellcheck source=lib_obsrc.sh
. "$here/lib_obsrc.sh"
rc=0
n=0
mapfile -t srcs < <(ob_files "$src" '*.c')
printf '%s\n' "${srcs[@]}" | ob_unique_basenames || exit 1
ob_scan_count check_el2_xn src-c "${#srcs[@]}"
for f in "${srcs[@]}"; do
    # one line per call: the arguments of mmu_add_mapping( ... ) / mmu_pt_add( ... ), whitespace squeezed
    while IFS= read -r call; do
        case "$call" in
            *MAIR_IDX_DEVICE_*|*MAIR_IDX_NORMAL_NC*)
                n=$((n + 1))
                perms=${call##*,}
                perms=${perms//[[:space:]]/}
                case "$perms" in
                    PERM_RW|PERM_RW_EL0) ;;
                    *) echo "check_el2_xn: $(basename "$f"): device/NC mapping with $perms: $call" >&2; rc=1 ;;
                esac ;;
        esac
    done < <(perl -0777 -ne 'while (/\b(?:mmu_add_mapping|mmu_pt_add)\s*\(([^;]*?)\)\s*;/sg) { my $a = $1; $a =~ s/\s+/ /g; print "$a\n"; }' "$f")
done
if [ "$n" -lt 10 ]; then
    echo "check_el2_xn: only $n device/NC mapping calls found (expected those of memory.c, fb.c and ui_mtp_probe.c)" >&2
    rc=1
fi
[ "$rc" -eq 0 ] && echo "check_el2_xn: $n device/NC mappings, all execute-never"
exit $rc
