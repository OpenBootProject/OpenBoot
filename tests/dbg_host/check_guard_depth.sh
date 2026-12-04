#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# The source and object guards scan the firmware at fixed levels; the SoC homes (openboot/src/soc/<soc>/, openboot/src/dbg/soc/<soc>/ and the matching
# build directories) must be inside that scope (lib_obsrc.sh). This proves it:
#  1. lib_obsrc.sh itself: ob_files / ob_objs see L and L/soc/*/ and nothing deeper or elsewhere; the duplicate-basename, find and must-exist helpers fail as they should.
#  2. For every converted source-scanning guard: a copy of the repository layout (openboot without build, tests/dbg_host, the UEFI package files) gets one minimal
#     violation of the guard's own rule planted at openboot/src/soc/zz/ (and at openboot/src/dbg/soc/zz/ for the guards that scan dbg/); the guard run from the copy must fail,
#     and after the plant is removed it must give the verdict it gives before the plant and on the real tree.
#     A guard that cannot be pointed at the copy is named with 'no planted test possible'.
# Final line: `check_guard_depth: PASS` or `check_guard_depth: FAIL <reason>`.
set -uo pipefail
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../.." && pwd)
# shellcheck source=lib_obsrc.sh
. "$here/lib_obsrc.sh"
tmp=$(mktemp -d) || { echo "check_guard_depth: FAIL no scratch directory"; exit 1; }
trap 'rm -rf "$tmp"' EXIT
fail=0
bad() { echo "check_guard_depth: $1" >&2; fail=1; }

# ---- 1. the helper
b=$tmp/lib
mkdir -p "$b/build/soc/zz" "$b/build/dbg/soc/zz" "$b/build/dbg" "$b/build/other/soc/zz" "$b/build/soc/zz/deeper"
for f in build/a.o build/soc/zz/x.o build/dbg/c.o build/dbg/soc/zz/y.o build/other/soc/zz/n.o build/soc/zz/deeper/d.o build/soc/zz/note.txt; do : >"$b/$f"; done
got=$(ob_objs "$b/build" | sed "s,^$b/,," | tr '\n' ' ')
[ "$got" = "build/a.o build/soc/zz/x.o " ] || bad "ob_objs build saw '$got'"
got=$(ob_objs "$b/build/dbg" | sed "s,^$b/,," | tr '\n' ' ')
[ "$got" = "build/dbg/c.o build/dbg/soc/zz/y.o " ] || bad "ob_objs build/dbg saw '$got'"
got=$(ob_files "$b/build" '*.o' '*.txt' | sed "s,^$b/,," | tr '\n' ' ')
[ "$got" = "build/a.o build/soc/zz/x.o build/soc/zz/note.txt " ] || bad "ob_files with two globs saw '$got'"
[ -z "$(ob_files "$b/nowhere" '*.c')" ] || bad "ob_files on a missing directory printed something"
printf '%s\n' build/a.o build/soc/zz/x.o | ob_unique_basenames || bad "ob_unique_basenames refused distinct names"
printf '%s\n' build/a.o build/soc/zz/a.o 2>/dev/null | ob_unique_basenames 2>/dev/null && bad "ob_unique_basenames accepted a duplicate"
[ "$(printf '%s\n' build/a.o build/soc/zz/x.o | ob_find_base x.o)" = build/soc/zz/x.o ] || bad "ob_find_base did not find x.o"
printf '%s\n' build/a.o | ob_find_base x.o >/dev/null && bad "ob_find_base found a missing name"
printf '%s\n' build/a.o build/soc/zz/x.o | ob_must_exist t a.o x.o || bad "ob_must_exist refused present names"
printf '%s\n' build/a.o | ob_must_exist t a.o x.o 2>/dev/null && bad "ob_must_exist accepted a missing name"
[ "$(ob_scan_count g k 3)" = "scan-count g k 3" ] || bad "ob_scan_count format"
case "$(ob_scan_count g k 3)" in check_*) bad "scan-count line looks like a proof line" ;; esac
echo "check_guard_depth: lib_obsrc.sh ob_objs ob_files ob_unique_basenames ob_find_base ob_must_exist ob_scan_count ok"

# ---- 2. planted violations
# Every guard gets its own copy of the layout (the guards compute their root from their own location); the object-level scratch builds of the
# guards need devices/, include/ and tools/ (the generators) as they are: those are linked, not copied.
mk_tree() { # NAME
    local t=$tmp/tree-$1
    mkdir -p "$t"
    tar -C "$root" --exclude=openboot/build --exclude=tests/dbg_host/build --exclude=__pycache__ -cf - openboot tests/dbg_host uefi/OpenBootPkg | tar -C "$t" -xf -
    local d
    for d in devices include tools; do ln -s "$root/$d" "$t/$d"; done
    printf '%s\n' "$t"
}
verdict() { # DIR GUARD [ENV=VAL]: "rc|last line" of the guard run from DIR/tests/dbg_host
    local out rc
    out=$(cd "$1" && env ${3:+"$3"} bash "$2" 2>&1)
    rc=$?
    printf '%s|%s\n' "$rc" "$(tail -n 1 <<<"$out")"
}
# guard spec: GUARD|ENV|RELPATH|EXPECT|CONTENT, RELPATH below openboot/src, EXPECT text the failing output must contain, CONTENT with \n escapes.
# The rule each plant breaks is the guard's own (read the guard's header).
elf=$root/openboot/build/openboot-raw.elf
specs=(
'check_nor_readonly||soc/zz/planted_check_nor_readonly.c|nor_write_span|void zz_planted(void)\n{\n    nor_write_span(0, 0, 0);\n}'
'check_nor_readonly||dbg/soc/zz/planted_check_nor_readonly.c|nor_write_span|void zz_planted(void)\n{\n    nor_write_span(0, 0, 0);\n}'
'check_el2_xn||soc/zz/planted_check_el2_xn.c|device/NC mapping with PERM_RWX|void zz_planted(void)\n{\n    mmu_add_mapping(0x1000, 0x1000, 0x4000, MAIR_IDX_DEVICE_nGnRnE, PERM_RWX);\n}'
'check_boundary||dbg/soc/zz/planted_check_boundary.c|boundary-src: |unsigned long zz_planted(const char *s)\n{\n    return strlen(s);\n}'
'check_gts_host||dbg/soc/zz/planted_check_gts_host.c|FAIL G1|int zz_planted(void)\n{\n    return tsens_gts_step(0, 0, 0, 0, 0);\n}'
'check_ob_ns||soc/zz/planted_check_ob_ns.c|rule 1|void zz_planted(void)\n{\n    ob_settings_commit(0, 0, 0, 0, 0, 0);\n}'
'check_ob_ns||dbg/soc/zz/planted_check_ob_ns.c|rule 1|void zz_planted(void)\n{\n    ob_settings_commit(0, 0, 0, 0, 0, 0);\n}'
'check_ob_ns||soc/zz/el2_planted_check_ob_ns.c|rule 2|void zz_planted(void)\n{\n    nvram_commit(0, 0);\n}'
'check_ondemand||dbg/soc/zz/planted_check_ondemand.c|the debug core knows the main core'"'"'s on-demand start|void zz_planted(void)\n{\n    hold_ondemand_service();\n}'
'check_usbpt_phykick||soc/zz/planted_check_usbpt_phykick.c|usb_phy2_sequence callers are|void zz_planted(void)\n{\n    usb_phy2_sequence(0);\n}'
'check_usbpt_phykick||dbg/soc/zz/planted_check_usbpt_phykick.c|usb_phy2_sequence callers are|void zz_planted(void)\n{\n    usb_phy2_sequence(0);\n}'
'check_cpuperf_nowrite||soc/zz/cpuperf_planted_check_cpuperf_nowrite.c|FAIL 1b|void zz_planted(void)\n{\n    write64(0x1000, 1);\n}'
)
# the nvme_nowrite guard needs the built image (NVME_NOWRITE_ELF, an existing override), the LLVM tools and the build directory for its scratch objects
if [ -f "$elf" ] && command -v clang >/dev/null 2>&1 && command -v llvm-nm >/dev/null 2>&1 && command -v llvm-objdump >/dev/null 2>&1; then
    specs+=('check_nvme_nowrite|NVME_NOWRITE_ELF='"$elf"'|soc/zz/planted_check_nvme_nowrite.c|rule 7c|static unsigned long zz_planted = sizeof(nvme_wlatch_st);'
            'check_nvme_nowrite|NVME_NOWRITE_ELF='"$elf"'|dbg/soc/zz/planted_check_nvme_nowrite.c|rule 7c|static unsigned long zz_planted = sizeof(nvme_wlatch_st);')
else
    echo "check_guard_depth: check_nvme_nowrite: no planted test possible here (it needs the built image and the LLVM tools); the scan level is covered by the lib_obsrc.sh checks"
fi
echo "check_guard_depth: check_nvme_quiet: no planted test possible (it scans objects only, through ob_objs: covered by the lib_obsrc.sh checks)"

guards=()
for sp in "${specs[@]}"; do
    g=${sp%%|*}
    case " ${guards[*]:-} " in *" $g "*) ;; *) guards+=("$g") ;; esac
done

# phase A, one at a time: the verdict of each guard on the real tree (some guards rebuild objects of the real build directory)
declare -A real
for g in "${guards[@]}"; do
    e=""
    for sp in "${specs[@]}"; do [ "${sp%%|*}" = "$g" ] && { IFS='|' read -r _ e _ <<<"$sp"; break; }; done
    real[$g]=$(verdict "$root" "tests/dbg_host/$g.sh" "$e")
done

# phase B, one guard per background job: plants in its own copy
run_guard() { # GUARD: prints the report lines, ends with "RESULT ok" or "RESULT bad"
    local g=$1 t sp e rel expect content out rc after planted=0 ok=1
    t=$(mk_tree "$g")
    for sp in "${specs[@]}"; do
        [ "${sp%%|*}" = "$g" ] || continue
        IFS='|' read -r _ e rel expect content <<<"$sp"
        if [ -n "$e" ] && [ ! -e "$t/openboot/build" ]; then ln -s "$root/openboot/build" "$t/openboot/build"; fi
        mkdir -p "$t/openboot/src/${rel%/*}"
        printf '%b\n' "$content" >"$t/openboot/src/$rel"
        out=$(cd "$t/tests/dbg_host" && env ${e:+"$e"} bash "./$g.sh" 2>&1)
        rc=$?
        rm -f "$t/openboot/src/$rel"
        if [ "$rc" -eq 0 ]; then echo "check_guard_depth: $g: a plant at src/$rel was not rejected (rc 0)"; ok=0; continue; fi
        if ! grep -qF -- "$expect" <<<"$out"; then echo "check_guard_depth: $g: the plant at src/$rel failed, but not through '$expect'"; ok=0; continue; fi
        planted=$((planted + 1))
        printf 'check_guard_depth: %-24s %-54s PLANT FAIL (expected, rc %s)\n' "$g" "src/$rel" "$rc"
    done
    after=$(verdict "$t" "tests/dbg_host/$g.sh" "$e")
    # the real tree has a firmware build that the copy lacks, and the object-level verdict of check_boundary depends on that build: for it the copy must
    # skip the object scan cleanly and the real tree's source scan must have no hit
    case $g in
        check_boundary)
            [ "$after" = "0|SKIP boundary: no firmware build" ] || { echo "check_guard_depth: $g: after the plants were removed the verdict is '$after'"; ok=0; }
            ! bash "$here/$g.sh" 2>&1 | grep -q '^boundary-src: ' || { echo "check_guard_depth: $g: the real tree has a source hit"; ok=0; } ;;
        *) [ "$after" = "${real[$g]}" ] || { echo "check_guard_depth: $g: after the plants were removed the verdict is '$after', the real tree's is '${real[$g]}'"; ok=0; } ;;
    esac
    [ "$ok" = 1 ] && printf 'check_guard_depth: %-24s CLEAN same verdict as the real tree (rc %s)\n' "$g" "${after%%|*}"
    [ "$ok" = 1 ] && echo "RESULT ok $planted" || echo "RESULT bad $planted"
}
for g in "${guards[@]}"; do run_guard "$g" >"$tmp/res-$g" 2>&1 & done
wait
n_plants=0
for g in "${guards[@]}"; do
    grep -v '^RESULT ' "$tmp/res-$g"
    if grep -q '^RESULT ok ' "$tmp/res-$g"; then n_plants=$((n_plants + $(sed -n 's/^RESULT ok //p' "$tmp/res-$g"))); else bad "$g: see above"; fi
done

[ "$n_plants" -ge 12 ] || bad "only $n_plants planted tests ran"
if [ "$fail" -ne 0 ]; then echo "check_guard_depth: FAIL"; exit 1; fi
echo "check_guard_depth: PASS"
