#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# The launch latch of the dcpext sessions and the stage 2 hide that replaces it in OB_DCPX images (plan W1 step 7, D1, R-D3 .. R-D5). Source checks:
#  (a) R-D3: dcpx_attached() loops over every session (dcpx_sess.c); the latch sites in proxy.c (P_VECTOR, P_KBOOT_BOOT) and sideload_main.c stay
#      for every image that links the dcpext sessions (TB_DP_VIDEO or OB_DCPX) and test dcpx_attached() alone: no hide condition, no other
#      switch, since no stage 2 stands on those paths.
#  (b) uefi_launch.c: the latch before the debug core is given away is compiled for TB_DP_VIDEO (the one other image that links the sessions;
#      OB_DCPX and TB_DP_VIDEO exclude each other) and for no OB_DCPX image; in OB_DCPX the launch condition is "latched" (dcpx_el2_latched_mask,
#      R-D4), the hide plan is built on the path before el2_guest_launch_uefi, and the launch call passes it; no OB_DCPX launch without a plan.
#  (c) el2_guest.c: the hide runs inside el2_guest_launch_uefi before the AGX gate and the first guest entry, its failure branch is a noreturn
#      function, the AGX gate list gets the ranges, and nothing of it is outside #ifdef OB_DCPX.
#  (d) dcpx_attach() is called from dcpx.c, dcpx_el2.c (uefi_prepare's attach_all) and tbmon_dp.c only, and dcpx_el2_attach_all() from
#      uefi_launch.c's uefi_prepare only.
#  (e) R-D5: the four pools are reserved before the heap snapshot and the window check of uefi_prepare, and the hide plan takes the pools from the
#      same source the reserve fills (dcpx_pool_given); the reserved set equals the hidden set (host test: test_dcpx_svc
#      hidden_dram_set_equals_the_reserved_pools_plus_the_table_pages, run by this check).
#  (f) dcpx_el2.c: the one DRAM reader of the plan (dram_rd64) refuses an address outside DRAM before it reads, and is the only function besides the
#      guarded MMIO accessors that holds a read primitive for the plan's table walk.
#  (g) the shared-register-page check exempts exactly the session's own display pipe node dispext<N>, and not admac-dispext*.
# Usage: check_dcpx_hide.sh   (a clean worktree is not needed; nothing is built except the host test of (e))
set -uo pipefail
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../.." && pwd)
src=$root/openboot/src
fail=0
bad() { echo "check_dcpx_hide: $1" >&2; fail=1; }

# strip // and /* */ (one line) comments
strip() { sed -e 's://.*$::' -e 's:/\*.*\*/::g' "$1"; }
# lines (number: text) of FILE matching RE that are NOT inside an #ifdef/#if whose condition matches COND (nesting counted; #else/#elif end it)
outside() { # FILE COND RE
    awk -v cond="${2//\\/\\\\}" -v re="${3//\\/\\\\}" '
        /^[ \t]*#[ \t]*if/ { depth++; st[depth] = ($0 ~ cond) ? 1 : 0; next }
        /^[ \t]*#[ \t]*endif/ { if (depth) depth--; next }
        /^[ \t]*#[ \t]*(else|elif)/ { if (depth) st[depth] = 0; next }
        { line = $0; sub(/\/\/.*$/, "", line); gsub(/\/\*[^*]*\*\//, "", line)
          if (line ~ re) { ok = 0; for (i = 1; i <= depth; i++) if (st[i]) ok = 1; if (!ok) print NR ": " $0 } }' "$1"
}
# the line numbers of lines matching RE inside an #ifdef/#if whose condition matches COND
inside() { # FILE COND RE
    awk -v cond="${2//\\/\\\\}" -v re="${3//\\/\\\\}" '
        /^[ \t]*#[ \t]*if/ { depth++; st[depth] = ($0 ~ cond) ? 1 : 0; next }
        /^[ \t]*#[ \t]*endif/ { if (depth) depth--; next }
        /^[ \t]*#[ \t]*(else|elif)/ { if (depth) st[depth] = 0; next }
        { line = $0; sub(/\/\/.*$/, "", line); gsub(/\/\*[^*]*\*\//, "", line)
          if (line ~ re) { ok = 0; for (i = 1; i <= depth; i++) if (st[i]) ok = 1; if (ok) print NR ": " $0 } }' "$1"
}
firstline() { grep -n -- "$2" "$1" | head -1 | cut -d: -f1; }

# ---- (a) R-D3 ----
sess=$src/dcpx/dcpx_sess.c
body=$(awk '/^bool dcpx_attached\(void\)/ { on = 1 } on { print } on && /^}/ { exit }' "$sess")
grep -q 'for (unsigned i = 0; i < DCPX_NSESS; i++)' <<<"$body" && grep -q 'dcpx_sess(i)->z.latched' <<<"$body" || bad "dcpx_attached() does not loop over every session's latch (R-D3)"
latch_cond='(defined\(TB_DP_VIDEO\) \|\| defined\(OB_DCPX\))|ifdef[ \t]+TB_DP_VIDEO'
for f in proxy.c sideload_main.c; do
    n=$(strip "$src/$f" | grep -c 'dcpx_attached()')
    want=1; [ "$f" = proxy.c ] && want=2
    [ "$n" = "$want" ] || bad "$f: expected $want dcpx_attached() latch site(s), found $n"
    o=$(outside "$src/$f" 'defined\(TB_DP_VIDEO\) \|\| defined\(OB_DCPX\)' 'dcpx_attached\(\)')
    [ -z "$o" ] || { echo "$o" >&2; bad "$f: a latch site is not compiled for every image that links the dcpext sessions (#if defined(TB_DP_VIDEO) || defined(OB_DCPX))"; }
    # the condition of each site is dcpx_attached() alone
    o=$(strip "$src/$f" | grep 'dcpx_attached()' | grep -v '^[ \t]*if (dcpx_attached())')
    [ -z "$o" ] || { echo "$o" >&2; bad "$f: a latch site tests more than dcpx_attached()"; }
    grep -q 'defined(TB_DP_VIDEO) || defined(OB_DCPX)' "$src/$f" && grep -q 'dcpx/dcpx.h' "$src/$f" || bad "$f: dcpx.h is not included for the latch"
done

# ---- (b) uefi_launch.c ----
ul=$src/uefi_launch.c
o=$(outside "$ul" 'ifdef[ \t]+TB_DP_VIDEO' 'dcpx_attached\(\)')
# the one other use of dcpx_attached() in uefi_launch.c is inside OB_DCPX's hide path (dcpx_el2_latched_mask is the OB_DCPX spelling); none outside TB_DP_VIDEO
[ -z "$o" ] || { echo "$o" >&2; bad "uefi_launch.c: dcpx_attached() outside #ifdef TB_DP_VIDEO (the latch of every image without OB_DCPX that links the sessions)"; }
o=$(inside "$ul" 'ifdef[ \t]+OB_DCPX' 'dcpx_attached\(\)')
[ -z "$o" ] || { echo "$o" >&2; bad "uefi_launch.c: the interim latch dcpx_attached() is still compiled in OB_DCPX images (the hide replaced it)"; }
l_latch=$(firstline "$ul" 'launch latch (plan tb5-dp 2.6)')
[ -n "$l_latch" ] || bad "uefi_launch.c: the TB_DP_VIDEO latch is missing"
grep -q 'dcpx_el2_hide_prepare(forbid, (u32)nf, verbose)' "$ul" || bad "uefi_launch.c: no dcpx_el2_hide_prepare call (the hide plan is never built)"
l_plan_first=$(firstline "$ul" 'dcpx_launch_hide(fd_base')
l_plan_last=$(grep -n 'dcpx_launch_hide(fd_base' "$ul" | tail -1 | cut -d: -f1)
l_launch=$(firstline "$ul" 'el2_guest_launch_uefi(entry')
l_prep=$(firstline "$ul" 'prepared = uefi_prepare(fd_base')
if [ -n "$l_plan_first" ] && [ -n "$l_launch" ] && [ -n "$l_prep" ]; then
    [ "$l_plan_first" -gt "$l_prep" ] || bad "uefi_launch.c: the hide plan is built before the dcpext sessions are attached (uefi_prepare)"
    [ "$l_plan_last" -lt "$l_launch" ] || bad "uefi_launch.c: the last hide plan is built after the launch call"
fi
o=$(strip "$ul" | grep -c 'dcpx_launch_hide(fd_base')
[ "$o" -ge 2 ] || bad "uefi_launch.c: the plan is not rebuilt right before the launch (the early one can go stale in a re-prepare)"
# the final plan is built (it prints and may refuse) before the hand-over: ahead of the lifeline sync, the debug stage change and the cache clean
l_sync=$(firstline "$ul" 'Snapshot the log onto the SSD before the jump')
l_stage=$(firstline "$ul" 'dbg_main_set_stage(DBG_STAGE_IN_UEFI)')
if [ -z "$l_sync" ] || [ -z "$l_stage" ] || [ -z "$l_plan_last" ]; then
    bad "uefi_launch.c: a landmark of the final plan is missing (sync '$l_sync', stage '$l_stage', plan '$l_plan_last')"
else
    [ "$l_plan_last" -lt "$l_sync" ] && [ "$l_plan_last" -lt "$l_stage" ] || bad "uefi_launch.c: the final hide plan is built after the lifeline sync or the debug stage change (it prints and can refuse)"
fi
grep -A4 'el2_guest_launch_uefi(entry' "$ul" | grep -q ', &hide' && grep -q 'hide.plan = dcpx_el2_hide_get();' "$ul" || bad "uefi_launch.c: the launch call does not pass the hide plan"
o=$(outside "$ul" 'ifdef[ \t]+OB_DCPX|defined\(OB_DCPX\)' 'dcpx_el2_|el2_guest_hide')
[ -z "$o" ] || { echo "$o" >&2; bad "uefi_launch.c: the dcpext glue is outside #ifdef OB_DCPX"; }
grep -q 'dcpx_el2_latched_mask' "$ul" || bad "uefi_launch.c: the OB_DCPX launch does not decide on the latched mask (R-D4)"

# ---- (c) el2_guest.c / el2_guest.h ----
eg=$src/el2_guest.c
o=$(outside "$eg" 'ifdef[ \t]+OB_DCPX|defined\(OB_DCPX\)' 'dcpx_hide_|dcpx_el2_|el2_guest_hide')
[ -z "$o" ] || { echo "$o" >&2; bad "el2_guest.c: the hide is outside #ifdef OB_DCPX"; }
o=$(outside "$src/el2_guest.h" 'ifdef[ \t]+OB_DCPX|defined\(OB_DCPX\)' 'el2_guest_hide|dcpx_hide')
[ -z "$o" ] || { echo "$o" >&2; bad "el2_guest.h: the hide is outside #ifdef OB_DCPX"; }
l_def=$(firstline "$eg" '^void __attribute__((noreturn)) el2_guest_launch_uefi(')
l_apply=$(awk -v s="${l_def:-0}" 'NR > s && /dcpx_hide_apply\(/ { print NR; exit }' "$eg")
l_ref=$(awk -v s="${l_def:-0}" 'NR > s && /dcpx_hide_refused\(/ { print NR; exit }' "$eg")
l_gate=$(awk -v s="${l_def:-0}" 'NR > s && /agx_guest_launch_gate\(\)/ { print NR; exit }' "$eg")
l_enter=$(awk -v s="${l_def:-0}" 'NR > s && /el2_guest_enter\(\)/ { print NR; exit }' "$eg")
l_arm=$(awk -v s="${l_def:-0}" 'NR > s && /el2_guest_arm_tick\(\)/ { print NR; exit }' "$eg")
if [ -z "$l_def" ] || [ -z "$l_apply" ] || [ -z "$l_ref" ] || [ -z "$l_gate" ] || [ -z "$l_enter" ] || [ -z "$l_arm" ]; then
    bad "el2_guest.c: a landmark of the hide is missing (launch '$l_def', apply '$l_apply', refused '$l_ref', gate '$l_gate', arm '$l_arm', enter '$l_enter')"
else
    [ "$l_apply" -lt "$l_gate" ] && [ "$l_apply" -lt "$l_arm" ] && [ "$l_apply" -lt "$l_enter" ] || bad "el2_guest.c: the hide runs after the AGX gate, the tick arm or the first guest entry"
    [ "$l_ref" -ge "$l_apply" ] && [ "$l_ref" -le $((l_apply + 6)) ] || bad "el2_guest.c: the hide's failure branch (dcpx_hide_refused) does not sit at the apply call"
    # the apply call is an `if` whose branch is the refusal, and it is after the begin of the AGX list (the ranges are recorded as hidden)
    sed -n "$((l_apply - 3)),$((l_ref))p" "$eg" | grep -q 'if (' || bad "el2_guest.c: the hide's result is not tested"
fi
grep -q 'static void __attribute__((noreturn)) dcpx_hide_refused(' "$eg" || bad "el2_guest.c: dcpx_hide_refused is not a noreturn function"
awk '/^static void __attribute__\(\(noreturn\)\) dcpx_hide_refused\(/ { on = 1 } on { print } on && /^}/ { exit }' "$eg" | grep -q 'for (;;)' || bad "el2_guest.c: dcpx_hide_refused can return (no parking loop)"
grep -q 'DBG_STAGE_PARKED' <(awk '/^static void __attribute__\(\(noreturn\)\) dcpx_hide_refused\(/ { on = 1 } on { print } on && /^}/ { exit }' "$eg") || bad "el2_guest.c: dcpx_hide_refused does not mark the main stage parked"
grep -q 'dcpx_hide_apply(&el2_vm.s2, hide->plan, dcpx_el2_latched_mask()' "$eg" || bad "el2_guest.c: the hide is not applied with the plan and the latched mask of the launch moment (R-D4)"
awk '/dcpx_hide_report\(hide->plan, &hf\);/ { on = 1; next } on && /dc_civac_range\(\(void \*\)LIFELINE_REGION_BASE/ { f = 1 } on && /tz_unmap\(\)/ { exit } END { exit !f }' "$eg" || bad "el2_guest.c: the lifeline ring is not cleaned to PoC after the hide's pass line"
grep -q '!hide ||' "$eg" || bad "el2_guest.c: an OB_DCPX launch without a hide plan is not refused"
grep -q 'dcpx_hide_list(hide->plan);' "$eg" && awk '/^static void dcpx_hide_list\(/ { on = 1 } on { print } on && /^}/ { exit }' "$eg" | grep -q 'el2_agx_guest_hide(' || bad "el2_guest.c: the AGX gate list does not get the ranges of the hide"
# launch signature: the hide parameter exists only in OB_DCPX images
grep -n 'const struct el2_guest_hide \*hide' "$eg" "$src/el2_guest.h" >/dev/null || bad "the hide parameter of el2_guest_launch_uefi is missing"
# self-test of the helpers: a name outside the switch is found, inside is not
tmp=$(mktemp -d); trap 'rm -rf "$tmp"' EXIT
printf 'x();\n#ifdef OB_DCPX\ndcpx_hide_apply();\n#endif\ndcpx_hide_apply();\n' >"$tmp/p.c"
[ -n "$(outside "$tmp/p.c" 'ifdef[ \t]+OB_DCPX' 'dcpx_hide_')" ] || bad "self-test: a hide call outside #ifdef OB_DCPX was not found"
[ "$(outside "$tmp/p.c" 'ifdef[ \t]+OB_DCPX' 'dcpx_hide_' | wc -l)" = 1 ] || bad "self-test: the hide call inside #ifdef OB_DCPX was reported"

# ---- (d) attach sites ----
o=$(grep -rn 'dcpx_attach[ \t]*(' "$src" --include=*.c | grep -v 'dcpx/dcpx.c:' | grep -v 'dcpx/dcpx_el2.c:' | grep -v 'soc/t6050/tbmon_dp.c:' | grep -v 'dcpx_attached')
[ -z "$o" ] || { echo "$o" >&2; bad "dcpx_attach is called outside dcpx.c, dcpx_el2.c and tbmon_dp.c"; }
o=$(grep -rn 'dcpx_el2_attach_all[ \t]*(' "$src" --include=*.c | grep -v 'dcpx/dcpx_el2.c:' | grep -v 'uefi_launch.c:')
[ -z "$o" ] || { echo "$o" >&2; bad "dcpx_el2_attach_all is called outside uefi_launch.c"; }
awk '/^static int uefi_prepare_once\(.*[^;]$/ { on = 1 } on && /dcpx_el2_attach_all\(forbid, dcpx_forbid\(fd_base, forbid\)\);/ { f = 1 } on && /^}/ { exit } END { exit !f }' "$ul" || bad "uefi_launch.c: dcpx_el2_attach_all() is not called inside uefi_prepare"

# the trial of the hide plan: attach_all asks for the plan of the gated sessions before the first attach, drops that trial plan, and the launch's plan is built from what really latched
aa=$(awk '/^void dcpx_el2_attach_all\(/ { on = 1 } on { print } on && /^}/ { exit }' "$src/dcpx/dcpx_el2.c")
seq=$(grep -nE 'hide_build\(forbid, \(u32\)nforbid, false, ok\) < 0|^    g_plan_ok = false;|attach_one\(n, ms\);' <<<"$aa" | sed -E 's/^[0-9]+: *//' | cut -c1-12 | tr '\n' '|')
[ "$seq" = "if (ok && (n|g_plan_ok = |attach_one(n|" ] || bad "dcpx_el2.c: attach_all does not try the hide plan, drop the trial, then attach ('$seq')"
grep -q 'return hide_build(forbid, nforbid, verbose, dcpx_el2_latched_mask());' "$src/dcpx/dcpx_el2.c" || bad "dcpx_el2.c: the launch's hide plan is not built from the latched sessions"

# ---- (e) R-D5 ----
l_res=$(firstline "$ul" 'dcpx_el2_reserve(fd_base, g_win)')
l_snap=$(firstline "$ul" 'u64 heap_end = (u64)heapblock_alloc(0);')
l_clr=$(firstline "$ul" 'rc = el2_clear_of_window(fd_base, g_win);')
if [ -z "$l_res" ] || [ -z "$l_snap" ] || [ -z "$l_clr" ]; then
    bad "uefi_launch.c: a landmark of the R-D5 order is missing (reserve '$l_res', snapshot '$l_snap', clear '$l_clr')"
else
    [ "$l_res" -lt "$l_snap" ] && [ "$l_res" -lt "$l_clr" ] || bad "uefi_launch.c: the pools are not reserved before the heap snapshot and the window check (R-D5)"
fi
el2c=$src/dcpx/dcpx_el2.c
grep -q 'dcpx_pool_given(s)' "$el2c" && awk '/^static int hide_build\(.*[^;]$/ { on = 1 } on { print } on && /^}/ { exit }' "$el2c" | grep -q 'dcpx_pool_given' || bad "dcpx_el2.c: the hide plan does not take the pools from dcpx_pool_given (the source of the reserve)"
# the whole output is read first: grep -q on a pipe ends early and the test dies of SIGPIPE once its output passes one stdio buffer (pipefail)
svc_out=$(make -s -C "$here" build/test_dcpx_svc >/dev/null 2>&1 && "$here/build/test_dcpx_svc" 2>&1)
printf '%s\n' "$svc_out" | grep -q 'PASS hidden_dram_set_equals_the_reserved_pools_plus_the_table_pages' || bad "host check: the reserved set equals the hidden set (test_dcpx_svc) did not pass"

# ---- (f) the DRAM reader of the plan ----
body=$(awk '/^static int dram_rd64\(/ { on = 1 } on { print } on && /^}/ { exit }' "$el2c")
[ -n "$body" ] || bad "dcpx_el2.c: dram_rd64 is missing"
grep -q 'el2_s2_in_dram(pa)' <<<"$body" && [ "$(grep -n 'el2_s2_in_dram' <<<"$body" | head -1 | cut -d: -f1)" -lt "$(grep -n 'g_rd64(' <<<"$body" | head -1 | cut -d: -f1)" ] || bad "dcpx_el2.c: dram_rd64 does not refuse an address outside DRAM before it reads"

# ---- (g) the display pipe exemption of the shared-register-page check ----
# dispext<N> (exact name, N a session index) is the session's own pipe: its aperture contains the session's blocks. No other dispext-named node is exempt
# (admac-dispext* is not matched by any exemption here).
pipe=$(awk '/^static bool is_own_pipe\(/ { on = 1 } on { print } on && /^}/ { exit }' "$el2c" | grep -v '^[ \t]*\*')
[ -n "$pipe" ] || bad "dcpx_el2.c: is_own_pipe is missing"
grep -q 'strncmp(name, "dispext", 7)' <<<"$pipe" && grep -q '!name\[8\]' <<<"$pipe" && grep -q "DCPX_NSESS" <<<"$pipe" || bad "dcpx_el2.c: is_own_pipe is not the exact dispext<N> name rule"
ours=$(awk '/^static bool is_ours\(/ { on = 1 } on { print } on && /^}/ { exit }' "$el2c")
grep -q 'is_own_pipe(name)' <<<"$ours" || bad "dcpx_el2.c: is_ours does not use is_own_pipe"
if grep -q 'admac' <<<"$ours$pipe"; then bad "dcpx_el2.c: admac-dispext is exempted from the shared register page check"; fi

[ "$fail" = 0 ] && echo "check_dcpx_hide: PASS"
exit "$fail"
