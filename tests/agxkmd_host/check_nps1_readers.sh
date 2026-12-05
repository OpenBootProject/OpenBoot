#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# NP-S1 (LazyInval): the lazy invalidate of CpuVisible 0 targets is safe only while every kernel CPU READ through the segment's cached
# mapping (seg_va) drops its own stale lines first. This guard lists the functions that touch seg_va / the segment pointers and fails when one is new, or when a known
# reader lost its invalidate (KeInvalidateRangeAllCaches / agx_wddm_cmo) in its body. A new reader must invalidate its source and be added here on purpose.
set -u
d="$(cd "$(dirname "$0")/../../win/gpu/agxkmd/wddm" && pwd)"; rc=0
fail() { echo "check_nps1_readers: $*"; rc=1; }
# functions (name) whose body contains a segment-pointer use; wddm.c and wdisp.c
users() { awk '/^[A-Za-z].*\)[ ]*\{?[ ]*$/ && !/;/ { fn=$0; sub(/\(.*/, "", fn); n=split(fn, w, /[ *]+/); fn=w[n] }
   /^[ \t]*\/\*/ || /^[ \t]*\*/ { next }
   /seg_ptr\(|pa_va\(|agx_wddm_pa_ptr\(|->seg_va/ && !/^static [^=]*\);/ && fn != "" { print fn }' "$1" | sort -u; }
body() { awk -v s="$2" '$0 ~ "^[A-Za-z].*[ *]" s "\\(" && !/;/ && !on {on=1} on {print} on && /^}/ {exit}' "$1"; }
# function : file : needs (regex of the invalidate that must be in the body; "-" = the function only computes a pointer, its callers are checked)
cat > /tmp/nps1_allow.$$ <<'LIST'
agx_wddm_seg_alloc agx_wddm.c agx_wddm_cmo
agx_wddm_seg_free agx_wddm.c -
agx_wddm_disp_seg_ptr agx_wddm.c -
agx_wddm_disp_seg_pa agx_wddm.c -
agx_wddm_disp_pa_va agx_wddm.c -
agx_wddm_pa_ptr agx_wddm.c -
agx_wddm_seg_ptr agx_wddm.c -
agx_wddm_virt_copy agx_wddm.c agx_wddm_cmo
agx_wddm_pb_notify_residency agx_wddm.c KeInvalidateRangeAllCaches
agx_wddm_avd_pa_write agx_wddm.c KeInvalidateRangeAllCaches
AgxDdiBuildPagingBuffer agx_wddm.c agx_wddm_cmo
agx_wddm_cache_cb agx_wddm.c KeInvalidateRangeAllCaches
agx_wddm_compl_map agx_wddm.c KeInvalidateRangeAllCaches
agx_wdisp_copy agx_wdisp.c KeInvalidateRangeAllCaches
agx_wdisp_ff_before_show agx_wdisp.c KeInvalidateRangeAllCaches
agx_wdisp_present_compressed agx_wdisp.c KeInvalidateRangeAllCaches
agx_wdisp_present agx_wdisp.c KeInvalidateRangeAllCaches
agx_wdisp_scan_view agx_wdisp.c -
agx_wdisp_scanout agx_wdisp.c KeInvalidateRangeAllCaches
LIST
for f in agx_wddm.c agx_wdisp.c; do
    for fn in $(users "$d/$f"); do
        grep -q "^$fn $f " /tmp/nps1_allow.$$ || fail "$f: $fn reads / maps the segment and is not in the audited list (it must invalidate its source, then be added here)"
    done
done
while read -r fn f need; do
    b=$(body "$d/$f" "$fn"); [ -n "$b" ] || { fail "$f: $fn not found"; continue; }
    [ "$need" = "-" ] && continue
    echo "$b" | grep -q "$need" || fail "$f: $fn lacks $need (a kernel read of segment memory must drop stale lines first)"
done < /tmp/nps1_allow.$$
rm -f /tmp/nps1_allow.$$
# NP-S1 review: the CPU blts WRITE rows of a possibly GPU-only (owed) destination: with LazyInval bit 0 they invalidate those rows before the write as well (a partial line would merge a stale one)
for fn in agx_wdisp_present agx_wdisp_present_compressed; do
    body "$d/agx_wdisp.c" "$fn" | grep -q "dst_inval_first" || fail "agx_wdisp.c: $fn lacks the destination invalidate before the write (dst_inval_first)"
done
grep -q "disp.dst_inval_first = (a->prm.lazy_inval & 1u)" "$d/agx_wddm.c" || fail "agx_wddm.c: dst_inval_first is not set from LazyInval bit 0"
[ $rc = 0 ] && echo "check_nps1_readers: ok"
exit $rc
