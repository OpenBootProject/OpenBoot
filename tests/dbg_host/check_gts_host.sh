#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# The G-TS temperature sweep has ONE producer, on the EL2 service core's tick (cpuperf_gts_host.c, called from cpuperf_svc_hook), so a DARK boot, which never starts the debug core,
# still has a guard input. The debug core must not sweep (a second writer of the seqlock carrier, and loads on the one core that a DARK boot never starts).
# debug_core_has_no_gts_producer:
#  G1  no source under openboot/src/dbg mentions tsens_gts_step, tsens_gts_publish, tsens_gts_init or g_gts_pub (comments do not count).
#  G2  no object of the firmware build's dbg/ directory references (or defines) one of those symbols.
#  G3  in the firmware build, the objects that reference tsens_gts_step are exactly cpuperf_gts_host.o (a build with tsens_gts.o but no such object, or with another one, fails).
#      Without any firmware build, or in a build without G-TS, the object rules are skipped.
#  Self-test (first): a planted dbg source with a call, a planted dbg object that references tsens_gts_step, a planted second caller next to the producer, and a G-TS build with no
#  producer object must each fail; a clean tree passes.
# Final line: `check_gts_host: PASS` or `check_gts_host: FAIL <rule> <reason>`.
# Usage: check_gts_host.sh   (LLVM_NM names the tool, CC the compiler of the self-test objects)
set -uo pipefail
here=$(cd "$(dirname "$0")" && pwd)
root=$here/../..
# shellcheck source=lib_obsrc.sh
. "$here/lib_obsrc.sh"
nm=${LLVM_NM:-llvm-nm}
cc=${CC:-clang}
syms='tsens_gts_step|tsens_gts_publish|tsens_gts_init|g_gts_pub'
report=0 # the scan counts are reported for the tree, not for the self-test fixtures
die() { echo "check_gts_host: FAIL $1 $2"; exit 1; }

# G1 over a directory of sources: prints the hits and returns 1 on any. Comments are stripped line by line (block comments that open and close on one line, // and the
# body lines of a multi-line block that start with `*`).
src_rule() {
    local d=$1 hits=""
    local f
    local -a files
    mapfile -t files < <(ob_files "$d" '*.c' '*.h')
    [ "$report" = 1 ] && ob_scan_count check_gts_host dbg-src "${#files[@]}"
    for f in "${files[@]}"; do
        hits+=$'\n'$(sed -e 's,/\*.*\*/,,g' -e 's,//.*$,,' -e '/^[[:space:]]*\*/d' -e '/^[[:space:]]*\/\*/d' "$f" | grep -nE "(^|[^A-Za-z0-9_])($syms)([^A-Za-z0-9_]|\$)" | sed "s,^,${f##*/}:,")
    done
    hits=$(sed '/^$/d' <<<"$hits")
    [ -z "$hits" ] && return 0
    echo "$hits" >&2
    return 1
}

# G2 and G3 over a build directory (objects of dbg/ and of the image). Prints the reason and returns 1 on a violation, 0 when the rule holds or does not apply.
obj_rule() {
    local bld=$1 o refs="" gts=0 out
    local -a dbgobjs=() allobjs=()
    mapfile -t dbgobjs < <(ob_objs "$bld/dbg")
    mapfile -t allobjs < <(ob_objs "$bld"; ob_objs "$bld/dbg")
    if [ "$report" = 1 ]; then
        ob_scan_count check_gts_host dbg-objs "${#dbgobjs[@]}"
        ob_scan_count check_gts_host all-objs "${#allobjs[@]}"
    fi
    [ ${#allobjs[@]} -gt 0 ] || return 0
    ob_objs "$bld" | ob_find_base tsens_gts.o >/dev/null && gts=1
    for o in "${dbgobjs[@]}"; do
        out=$("$nm" --format=just-symbols "$o") || { echo "llvm-nm failed on $o" >&2; return 1; }
        if grep -qxE "($syms)" <<<"$out"; then echo "dbg/${o##*/} references a G-TS producer symbol" >&2; return 1; fi
    done
    for o in "${allobjs[@]}"; do
        out=$("$nm" --undefined-only --format=just-symbols "$o") || { echo "llvm-nm failed on $o" >&2; return 1; }
        grep -qx 'tsens_gts_step' <<<"$out" && refs+=" ${o#"$bld"/}"
    done
    refs=${refs# }
    # the producer may sit in build/soc/<soc>/ (the object of a SoC home); a dbg/ object keeps its dbg/ prefix and never matches
    refs=$(sed -E 's,(^| )soc/[^/ ]+/,\1,g' <<<"$refs")
    if [ "$gts" = 0 ] && [ -z "$refs" ]; then return 0; fi
    if [ "$refs" != "cpuperf_gts_host.o" ]; then
        echo "objects referencing tsens_gts_step: '${refs:-none}' (want exactly cpuperf_gts_host.o)" >&2
        return 1
    fi
    return 0
}

# ---- self-test
tmp=$(mktemp -d) || die selftest "no scratch directory"
trap 'rm -rf "$tmp"' EXIT
mkdir -p "$tmp/src_ok" "$tmp/src_bad" "$tmp/b_ok/dbg" "$tmp/b_dbg/dbg" "$tmp/b_two/dbg" "$tmp/b_none/dbg"
printf '/* tsens_gts_step is not called here */\nint f(void) { return 0; }\n' >"$tmp/src_ok/dbg_core.c"
printf 'int f(void) { return tsens_gts_step(0, 0, 0, 0, 0); }\n' >"$tmp/src_bad/dbg_core.c"
printf 'int tsens_gts_step(void);\nint producer(void) { return tsens_gts_step(); }\n' >"$tmp/prod.c"
printf 'int tsens_gts_step(void) { return 0; }\n' >"$tmp/def.c"
printf 'int plain(void) { return 1; }\n' >"$tmp/plain.c"
for f in prod def plain; do "$cc" -c -o "$tmp/$f.o" "$tmp/$f.c" || die selftest "cannot compile the $f fixture"; done
cp "$tmp/def.o" "$tmp/b_ok/tsens_gts.o"; cp "$tmp/prod.o" "$tmp/b_ok/cpuperf_gts_host.o"; cp "$tmp/plain.o" "$tmp/b_ok/dbg/dbg_core.o"
cp "$tmp/def.o" "$tmp/b_dbg/tsens_gts.o"; cp "$tmp/prod.o" "$tmp/b_dbg/cpuperf_gts_host.o"; cp "$tmp/prod.o" "$tmp/b_dbg/dbg/dbg_core.o"
cp "$tmp/def.o" "$tmp/b_two/tsens_gts.o"; cp "$tmp/prod.o" "$tmp/b_two/cpuperf_gts_host.o"; cp "$tmp/prod.o" "$tmp/b_two/cpuperf_boot.o"
cp "$tmp/def.o" "$tmp/b_none/tsens_gts.o"; cp "$tmp/plain.o" "$tmp/b_none/cpuperf_gts_host.o"
src_rule "$tmp/src_ok" 2>/dev/null || die selftest "G1 rejected a clean source"
src_rule "$tmp/src_bad" 2>/dev/null && die selftest "G1 accepted a planted call in a dbg source"
obj_rule "$tmp/b_ok" 2>/dev/null || die selftest "G2/G3 rejected a clean build"
obj_rule "$tmp/b_dbg" 2>/dev/null && die selftest "G2 accepted a dbg object that references tsens_gts_step"
obj_rule "$tmp/b_two" 2>/dev/null && die selftest "G3 accepted a second caller beside the producer"
obj_rule "$tmp/b_none" 2>/dev/null && die selftest "G3 accepted a G-TS build with no producer object"

# ---- the tree
report=1
src_rule "$root/openboot/src/dbg" || die G1 "a debug-core source names a G-TS producer symbol (lines above)"
obj_rule "$root/openboot/build" || die G2/G3 "see above"
echo "check_gts_host: PASS"
