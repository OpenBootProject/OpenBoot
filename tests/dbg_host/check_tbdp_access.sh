#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# TB_DP_VIDEO (the monitor's DP video verbs: src/soc/t6050/tbmon_dp.c, src/dcpx/, src/tbcore/dp_phyclk.c; plan tb5-dp v2 4.1, 5.1):
#  1. The Makefile refuses TB_DP_VIDEO=1 with RELEASE=1, with TB_SVC_PWR=1 and with TB_SVC=1 (make -n; no build).
#  2. Every MMIO access of the new code goes through the allow-checked accessors of tbmon_dp.c:
#     - dcpx.c, dcpx_proto.c, dcpx_leaf.c and dp_phyclk.c name no MMIO primitive (read32 / write32 / read64 / write64 / set32 / clear32 / mask32 /
#       poll32 / writeread*), no asc_* / rtkit_* call and no tbmon_glue_rd32 / tbmon_glue_wr32;
#     - tbmon_dp.c names the primitives only inside g_rd32 / g_wr32 / g_rd64 / g_wr64, each of which is called only from the checked
#       dpx_* accessor of the same width, and every dpx_* accessor calls tbdp_access_check through check() first;
#     - with clang present, the three objects (compiled in a scratch copy with TB_DP_VIDEO=1) have no undefined symbol from the list
#       above (llvm-nm); without clang this part is a SKIP, reported as such.
#  3. The launch latch: uefi_launch() and uefi_prepare() call dcpx_attached() inside `#ifdef TB_DP_VIDEO` before anything else; so
#     do the chainload paths that replace the running image: sideload_image_stage() (sideload_main.c) and the proxy's P_VECTOR and
#     P_KBOOT_BOOT cases (proxy.c). No line of uefi_launch.c, sideload_main.c, proxy.c, tbmon_glue.c or tbmon_w.c names dcpx_ /
#     tbmon_dp outside such a block.
# Usage: check_tbdp_access.sh
set -uo pipefail
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../.." && pwd)
src=$root/openboot/src
fail=0
skipped=()
bad() { echo "check_tbdp_access: $1" >&2; fail=1; }

# 1. refusals
mk() { env -u MAKEFLAGS -u MFLAGS -u MAKELEVEL make -s --no-print-directory -n -C "$root/openboot" USE_CLANG=1 MTFW_NONE=1 "$@" build/openboot.bin 2>&1; }
out=$(mk TB_DP_VIDEO=1 RELEASE=1)
grep -q 'TB_DP_VIDEO=1 is not allowed in a RELEASE image' <<<"$out" || bad "TB_DP_VIDEO=1 RELEASE=1 is not refused"
out=$(mk TB_DP_VIDEO=1 TB_SVC_PWR=1 USBPT_PHY_KICK=0)
grep -q 'TB_DP_VIDEO=1 and TB_SVC_PWR=1 exclude each other' <<<"$out" || bad "TB_DP_VIDEO=1 TB_SVC_PWR=1 is not refused"
out=$(mk TB_DP_VIDEO=1 TB_SVC=1)
grep -q 'TB_DP_VIDEO=1 and TB_SVC=1 exclude each other' <<<"$out" || bad "TB_DP_VIDEO=1 TB_SVC=1 is not refused"
out=$(mk TB_DP_VIDEO=1)
grep -q 'not allowed\|exclude each other' <<<"$out" && bad "TB_DP_VIDEO=1 alone is refused"

# 2. accessors
prims='(^|[^>.a-zA-Z0-9_])(read32|write32|read64|write64|set32|clear32|mask32|poll32|writeread32|writeread64|read16|write16|read8|write8)[ \t]*\('
others='(^|[^>.a-zA-Z0-9_])(asc_[a-z0-9_]+|rtkit_[a-z0-9_]+|tbmon_glue_rd32|tbmon_glue_wr32)[ \t]*\('
strip() { sed -e 's://.*$::' -e 's:/\*.*\*/::g' "$1"; } # line comments and one-line block comments
for f in dcpx/dcpx.c dcpx/dcpx_proto.c dcpx/dcpx_leaf.c tbcore/dp_phyclk.c; do
    o=$(strip "$src/$f" | grep -nE "$prims|$others")
    [ -z "$o" ] || { echo "$o" >&2; bad "$f names an MMIO primitive or a mailbox / glue accessor"; }
done
# tbmon_dp.c: the function each primitive sits in (a top-level function starts at column 0 with `static` or a type and an open paren)
fnof() { # FILE REGEX: prints "function:line" for each match
    awk -v re="${2//\\/\\\\}" '/^[a-z].*\(/ && !/;[ \t]*$/ { fn = $0; sub(/\(.*/, "", fn); n = split(fn, w, /[ \t*]+/); fn = w[n] }
                    { line = $0; sub(/\/\/.*$/, "", line); gsub(/\/\*[^*]*\*\//, "", line); if (line ~ re) print fn ":" NR }' "$1"
}
dp=$src/soc/t6050/tbmon_dp.c
while IFS= read -r m; do
    fn=${m%%:*}
    case "$fn" in g_rd32 | g_wr32 | g_rd64 | g_wr64) ;; *) bad "tbmon_dp.c: an MMIO primitive outside the guarded accessors ($m)" ;; esac
done < <(fnof "$dp" "$prims")
o=$(fnof "$dp" "$others")
[ -z "$o" ] || bad "tbmon_dp.c calls a mailbox / glue accessor: $o"
for w in rd32 wr32 rd64 wr64; do
    o=$(fnof "$dp" "(^|[^a-zA-Z0-9_])g_$w[ \\t]*\\(" | grep -v "^g_$w:" | grep -v "^dpx_$w:")
    [ -z "$o" ] || bad "tbmon_dp.c: g_$w is called outside dpx_$w ($o)"
    body=$(awk -v f="dpx_$w" '$0 ~ "^static int " f "\\(" { on = 1 } on { print } on && /^}/ { exit }' "$dp")
    grep -q 'check(pa, [48], TBSVC_ACC_[RW])' <<<"$body" || bad "tbmon_dp.c: dpx_$w does not call check() first"
    [ "$(grep -n 'check(' <<<"$body" | head -1 | cut -d: -f1)" -lt "$(grep -n "g_$w(" <<<"$body" | head -1 | cut -d: -f1)" ] ||
        bad "tbmon_dp.c: dpx_$w accesses before the check"
done
grep -q 'tbdp_access_check(dpx_state' "$dp" || bad "tbmon_dp.c: check() does not use tbdp_access_check"
# a failed dpxbar take-down may leave the mux set: every take-down records its result in the sticky LK.xbar_stuck, and the relink refuses on it
nt=$(strip "$dp" | grep -c 'tb_dpxbar_take_down(')
ns=$(strip "$dp" | grep -c 'LK.xbar_stuck |= ')
[ "$nt" -gt 0 ] && [ "$nt" = "$ns" ] || bad "tbmon_dp.c: $nt dpxbar take-downs but $ns record their result in LK.xbar_stuck"
[ "$(strip "$dp" | grep -c "if (LK.link_ran && LK.xbar_stuck)")" = 1 ] || bad "tbmon_dp.c: the relink does not refuse after a failed take-down"
# self-test of the function finder
printf 'static int g_rd32(int a)\n{\n    return read32(a);\n}\nstatic int other(void)\n{\n    return read32(0);\n}\n' >"${TMPDIR:-/tmp}/tbdp_plant.$$.c"
[ "$(fnof "${TMPDIR:-/tmp}/tbdp_plant.$$.c" "$prims" | tr '\n' ' ')" = "g_rd32:3 other:7 " ] || bad "self-test: the function finder is wrong"
rm -f "${TMPDIR:-/tmp}/tbdp_plant.$$.c"

# 2b. undefined symbols of the objects
if command -v clang >/dev/null 2>&1 && command -v llvm-nm >/dev/null 2>&1; then
    tmp=$(mktemp -d)
    trap 'rm -rf "$tmp"' EXIT
    mkdir -p "$tmp/ob"
    (cd "$root" && tar -c --exclude=openboot/build openboot include devices tools 2>/dev/null) | tar -x -C "$tmp/ob"
    if (cd "$tmp/ob/openboot" && env -u MAKEFLAGS -u MFLAGS -u MAKELEVEL make -s -j"$(nproc)" USE_CLANG=1 MTFW_NONE=1 TB_DP_VIDEO=1 \
        build/dcpx/dcpx.o build/dcpx/dcpx_proto.o build/dcpx/dcpx_leaf.o build/soc/t6050/tbmon_dp.o build/tbcore/dp_phyclk.o >"$tmp/build.log" 2>&1); then
        for o in dcpx/dcpx.o dcpx/dcpx_proto.o dcpx/dcpx_leaf.o soc/t6050/tbmon_dp.o tbcore/dp_phyclk.o; do
            u=$(llvm-nm -u "$tmp/ob/openboot/build/$o" | awk '{print $NF}' |
                grep -E '^(read32|write32|read64|write64|set32|clear32|mask32|poll32|writeread32|writeread64|asc_.*|rtkit_.*|tbmon_glue_rd32|tbmon_glue_wr32)$')
            [ -z "$u" ] || bad "$o has undefined MMIO / mailbox symbols: $(echo $u)"
        done
    else
        tail -20 "$tmp/build.log" >&2
        bad "the TB_DP_VIDEO objects do not compile in a scratch copy"
    fi
else
    skipped+=("object symbol check (no clang / llvm-nm)")
fi

# 3. launch latch and #ifdef hygiene
fbody() { # FILE FUNC: the body of a top-level function definition
    awk -v f="$2" '$0 ~ "^int " f "\\(" { on = 1 } on { print } on && /^}/ { exit }' "$1"
}
for fn in uefi_launch uefi_prepare; do
    body=$(fbody "$src/uefi_launch.c" "$fn")
    [ -n "$body" ] || { bad "uefi_launch.c: no definition of $fn"; continue; }
    first=$(grep -vE '^\{|^int |^[ \t]*$|^[ \t]*/\*.*\*/[ \t]*$|^[ \t]*(int|u64|bool) [a-z_]+( = [^;(]*)?;' <<<"$body" | head -2 | tr '\n' ' ')
    grep -qE '#ifdef TB_DP_VIDEO.*if \(dcpx_attached\(\)\)' <<<"$first" || bad "uefi_launch.c: $fn does not start with the dcpx_attached() latch ($first)"
done
body=$(fbody "$src/sideload_main.c" sideload_image_stage)
first=$(grep -vE '^\{|^int |^[ \t]*$|^[ \t]*(u64|u32|struct [a-z_]+|const char) [^(]*;' <<<"$body" | head -2 | tr '\n' ' ')
grep -qE '(#ifdef TB_DP_VIDEO|#if defined\(TB_DP_VIDEO\) \|\| defined\(OB_DCPX\)).*if \(dcpx_attached\(\)\)' <<<"$first" || bad "sideload_main.c: sideload_image_stage does not start with the dcpx_attached() latch ($first)"
for c in P_VECTOR P_KBOOT_BOOT; do
    first=$(awk -v c="$c" '$0 ~ "case " c ":" { on = 1; next } on { print; if (++n == 2) exit }' "$src/proxy.c" | tr '\n' ' ')
    grep -qE '(#ifdef TB_DP_VIDEO|#if defined\(TB_DP_VIDEO\) \|\| defined\(OB_DCPX\)).*if \(dcpx_attached\(\)\)' <<<"$first" || bad "proxy.c: case $c does not start with the dcpx_attached() latch ($first)"
done
callers=$(grep -rnE '\buefi_launch[ \t]*\(' "$src" --include=*.c | grep -vc ':int uefi_launch(')
echo "check_tbdp_access: uefi_launch() has $callers call sites; each passes the latch at the entry"
ifdef_only() { # FILE REGEX [IFDEF [COMBINED]]: lines matching outside an #ifdef TB_DP_VIDEO block (or outside a block of the one IFDEF alternative given); COMBINED=1 also
    # accepts `#if defined(TB_DP_VIDEO) || defined(OB_DCPX)` (the latch sites of proxy.c and sideload_main.c: an OB_DCPX image links the sessions too, check_dcpx_hide.sh pins them)
    awk -v re="${2//\\/\\\\}" -v alt="${3:-TB_DP_VIDEO}" -v comb="${4:-0}" '/^[ \t]*#[ \t]*if/ { depth++; st[depth] = ($0 ~ ("^[ \t]*#[ \t]*ifdef[ \t]+(TB_DP_VIDEO|" alt ")([ \t]|$)") || (comb == 1 && $0 ~ /^[ \t]*#[ \t]*if[ \t]+defined\(TB_DP_VIDEO\)[ \t]*\|\|[ \t]*defined\(OB_DCPX\)[ \t]*$/)) ? 1 : 0; next }
         /^[ \t]*#[ \t]*endif/ { if (depth) depth--; next }
         /^[ \t]*#[ \t]*(else|elif)/ { if (depth) st[depth] = 0; next }
         $0 ~ re { ok = 0; for (i = 1; i <= depth; i++) if (st[i]) ok = 1; if (!ok) print FILENAME ":" NR ": " $0 }' "$1"
}
for f in uefi_launch.c sideload_main.c proxy.c tbsvc/tbmon_glue.c tbsvc/tbmon_glue_int.h soc/t6050/tbmon_w.c; do
    alt=TB_DP_VIDEO
    [ "$f" = uefi_launch.c ] && alt=OB_DCPX # the OB_DCPX glue (dcpx_el2.h) is part of the uefi_launch.c sequence; check_ob_dcpx.sh pins its blocks
    if [ "$f" = proxy.c ] || [ "$f" = sideload_main.c ]; then
        # the latch (dcpx_attached(), its include) may also sit in the combined block; every other name of the DP video code only in TB_DP_VIDEO
        re='dcpx_|dcpx/|tbmon_dp|dpaux_ran|tbmon_w_(steps|dpaux_ran|enum|drain|dp_tunnel)'
        plain=$(ifdef_only "$src/$f" "$re" "$alt"); comb=$(ifdef_only "$src/$f" "$re" "$alt" 1)
        o=$comb
        # what only the combined form excuses must be a latch line
        extra=$(comm -23 <(sort <<<"$plain") <(sort <<<"$comb") | grep -vE 'dcpx_attached\(\)|dcpx/dcpx\.h')
        [ -z "$extra" ] || o=$o$'\n'$extra
    else
        o=$(ifdef_only "$src/$f" 'dcpx_|dcpx/|tbmon_dp|dpaux_ran|tbmon_w_(steps|dpaux_ran|enum|drain|dp_tunnel)' "$alt")
    fi
    [ -z "$o" ] || { echo "$o" >&2; bad "$f names the DP video code outside #ifdef TB_DP_VIDEO"; }
done

for s in "${skipped[@]}"; do echo "SKIP check_tbdp_access: $s"; done
[ $fail = 0 ] && echo "check_tbdp_access: PASS"
exit $fail
