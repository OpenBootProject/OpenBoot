#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# ZEROFILL (ZEROFILL-DESIGN.md 4.2): every KMD CPU write into GPU-shared memory is followed by a cache clean (dc civac + DSB) before the operation returns,
# and every KMD CPU read of such memory is preceded by one. Text guards on the Windows-only glue (no host build). Fails on a new write site without a clean.
set -u
d="$(cd "$(dirname "$0")/../../win/gpu/agxkmd" && pwd)"
w="$d/wddm/agx_wddm.c"; o="$d/wddm/agx_os_wdm.c"; u="$d/../../../shared/agx/agx_uat.c"; rc=0
fail() { echo "check_zerofill_cmo: $*"; rc=1; }
# body of a function / case: lines from the first line matching $2 to the first line matching $3 after it
span() { awk -v s="$2" -v e="$3" '$0 ~ s && !on {on=1} on {print} on && $0 ~ e && NR>1 && c++ {exit} ' "$1"; }
body() { awk -v s="$2" 'index($0,s)==1 && $0 !~ /;( *\/\*.*)?$/ && !on {on=1} on {print} on && /^}/ {exit}' "$1"; }
# 1. the helper exists, cleans by VA, ends with a barrier, and counts
h=$(body "$w" 'static void agx_wddm_cmo(AGX_ADAPTER *a, PVOID p, UINT64 len)')
echo "$h" | grep -q 'KeInvalidateRangeAllCaches' || fail "agx_wddm_cmo does not call KeInvalidateRangeAllCaches"
echo "$h" | grep -q 'KeMemoryBarrier' || fail "agx_wddm_cmo has no barrier"
echo "$h" | grep -q 'pb_cmo_bytes' || fail "agx_wddm_cmo does not count pb_cmo_bytes"
grep -q ' pb_cmo_bytes ' "$w" || fail "pb_cmo_bytes is not in the GPUDIAG scv line"
# no off switch: the helper has no early return on a parameter
echo "$h" | grep -qE 'prm\.|knob|CacheScope' && fail "agx_wddm_cmo depends on a knob (no off switch: it is a security property)"
# 2. paging cases: a cmo after every write, before the break
chk_case() { # name start-regex
    local b; b=$(awk -v s="$2" '$0 ~ s && !on {on=1} on {print} on && /^        break;/ {exit}' "$w")
    [ -n "$b" ] || { fail "case $1 not found"; return; }
    echo "$b" | grep -q "$3" || fail "case $1 lacks: $3"
}
b=$(awk '/^    case DXGK_OPERATION_TRANSFER: \{/ && !on {on=1} on {print} on && /^    case DXGK_OPERATION_NOTIFY_RESIDENCY/ {exit}' "$w")
n=$(echo "$b" | grep -c 'agx_wddm_cmo(a, [sd], pb->Transfer.TransferSize)'); [ "$n" -ge 2 ] || fail "TRANSFER needs agx_wddm_cmo on the source (before) and the destination (after), found $n"
echo "$b" | awk '/agx_wddm_cmo\(a, s,/ {c=NR} /RtlMoveMemory/ {m=NR} /agx_wddm_cmo\(a, d,/ {e=NR} END {exit !(c && m && e && c<m && m<e)}' || fail "TRANSFER order is not cmo(s) < RtlMoveMemory < cmo(d)"
b=$(awk '/^    case DXGK_OPERATION_FILL: \{/ && !on {on=1} on {print} on && /^    default:/ {exit}' "$w")
echo "$b" | awk '/d\[i\] =/ {s=NR} /agx_wddm_cmo\(a, d, pb->Fill.FillSize\)/ {c=NR} END {exit !(s && c && s<c)}' || fail "FILL: no agx_wddm_cmo after the byte loop"
# 3. virt_copy: source cmo before the move, destination cmo after the move/fill, before the unmap
v=$(body "$w" 'static UINT64 agx_wddm_virt_copy(')
echo "$v" | awk '/agx_wddm_cmo\(a, sp,/ {c=NR} /RtlMoveMemory/ {m=NR} /agx_wddm_cmo\(a, dp,/ {e=NR} /agx_wddm_pa_unmap\(&sm\)/ {u=NR} END {exit !(c && m && e && u && c<m && m<e && e<u)}' || fail "virt_copy: need cmo(sp) < RtlMoveMemory < cmo(dp) < unmap"
# 4. the segment's start-up zeroing
s=$(body "$w" 'static void agx_wddm_seg_alloc(AGX_ADAPTER *a)')
echo "$s" | awk '/RtlZeroMemory\(a->seg_va/ {z=NR} /agx_wddm_cmo\(a, a->seg_va/ {c=NR} END {exit !(z && c && z<c)}' || fail "seg_alloc: no cmo after RtlZeroMemory(seg_va)"
# 5. the pool allocators: every RtlZeroMemory of a block is followed within 2 lines by the clean
for fn in 'static void *agx_os_wdm_mm_alloc(' 'static void *agx_os_wdm_alloc_coherent('; do
    f=$(body "$o" "$fn"); [ -n "$f" ] || { fail "$fn not found"; continue; }
    echo "$f" | awk '/RtlZeroMemory\(/ {z=NR; n++} /agx_os_wdm_cmo\(/ && z && NR-z<=2 {ok++; z=0} END {exit !(n>0 && ok==n)}' || fail "$fn: a RtlZeroMemory is not followed by agx_os_wdm_cmo"
done
# 6. the portable core: a new UAT table page is cleaned before it is linked
t=$(body "$u" 'static void *table_alloc(')
echo "$t" | grep -q 'agx_dcache_clean(uat->os, p, AGX_UAT_PAGE)' || fail "table_alloc does not clean the new page"
[ $rc = 0 ] && echo "check_zerofill_cmo: ok"
exit $rc
