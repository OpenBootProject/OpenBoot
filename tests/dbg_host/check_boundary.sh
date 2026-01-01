#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# Link boundary (spec 5.1, section 8): debug-core objects reference only each other and the
# allow-list (init_cpu_noprint is the PC-1 addition, cpu_sleep is no longer called by the debug core: it parks, dbg_park.S). The dbg/ sources may not call libc string
# functions either, because the host tests link libc and would hide them.
# Usage: check_boundary.sh [objdir [srcdir]], by default the firmware build and openboot/src/dbg.
set -u
shopt -s nullglob
root=$(cd "$(dirname "$0")/../.." && pwd)
objdir=${1:-$root/openboot/build/dbg}
srcdir=${2:-$root/openboot/src/dbg}
# dbg_park_pad / dbg_park_pad_probe: the park pad (ABI 2) lives in the image's vector table (start.S, dbg/dbg_park_pad.inc), the only text a secondary core may fetch
# with the MMU off on a kernel-collection install (CPU17 analysis); the debug core branches there to park.
# adt / adt_getprop / adt_path_offset: the read-only device tree EL2 holds (the `hwprobe agxmem` resolver resolves
# its PAs from the live /arm-io/sgx properties, T-MEM; data reads of the ADT only, never a write).
# mmu_el2_readable: the address-translation gate of the same probe (and of rtkit.c's buffer check): a read-only
# AT instruction, no state of its own.
# ob_layout: the DBG region (and lifeline) base, derived once at the start of the boot (ob_layout.h) and read-only afterwards; a data read like adt.
allow=" ob_layout memcpy memset memcmp mmu_secondary_init dc_civac_range dc_cvac_range ic_ivau_range init_cpu_noprint cpu_sleep dbg_park_pad dbg_park_pad_probe adt adt_getprop adt_path_offset mmu_el2_readable "
rc=0

srcs=("$srcdir"/*.c)
if [ ${#srcs[@]} -eq 0 ]; then
    echo "boundary: no sources in $srcdir"
    exit 1
fi
hits=$(grep -nHE '(^|[^_[:alnum:]])(memmove|strlen|strcmp|strncmp|strcpy|strncpy|strchr|strstr|sprintf|snprintf)[[:space:]]*\(' \
    "${srcs[@]}" | cut -d: -f1,2)
if [ -n "$hits" ]; then
    sed 's/^/boundary-src: /' <<<"$hits"
    rc=1
fi

if [ $# -eq 0 ] && [ ! -f "$objdir/dbg_core.o" ]; then
    echo "SKIP boundary: no firmware build"
    exit $rc
fi

objs=()
for o in "$objdir"/*.o; do
    case ${o##*/} in
        dbg_prepare.o | dbg_main.o | dbg_mode.o | dbg_inline.o | dbg_sysregs.o) ;;
        *) objs+=("$o") ;;
    esac
done
# The pure units the debug core shares with the main core (the sensor tables, the PTD decoder: no I/O, no state of their own, no libc; HWPROBE) are part of
# the debug-core set: dbg_hwprobe.o may reference them, and their own references are checked like any other object's. The G-TS round (tsens_gts) is not one of them any more:
# it is driven by the EL2 service core (cpuperf_gts_host.c), and check_gts_host.sh keeps the debug core away from it.
if [ $# -eq 0 ]; then
    for u in ptd_decode tsens_t6050; do
        [ -f "$objdir/../$u.o" ] && objs+=("$objdir/../$u.o")
    done
fi
if [ ${#objs[@]} -eq 0 ]; then
    echo "boundary: no debug-core objects in $objdir"
    exit 1
fi

# a missing or failing llvm-nm must not read as "no symbols"
if ! defined=$(llvm-nm --defined-only --format=just-symbols "${objs[@]}"); then
    echo "boundary: llvm-nm failed on $objdir"
    exit 1
fi
defined=" ${defined//$'\n'/ } "
for o in "${objs[@]}"; do
    if ! undefined=$(llvm-nm --undefined-only --format=just-symbols "$o"); then
        echo "boundary: llvm-nm failed on $o"
        exit 1
    fi
    for s in $undefined; do
        if [[ $defined != *" $s "* && $allow != *" $s "* ]]; then
            echo "boundary: $o: $s"
            rc=1
        fi
    done
done
if [ $rc -eq 0 ]; then
    echo "check_boundary: ${#objs[@]} debug-core objects reference only the allow-list"
fi
exit $rc
