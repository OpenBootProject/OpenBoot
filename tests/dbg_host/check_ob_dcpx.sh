#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# OB_DCP_FLIP (src/dcp_flip.h, the display flip service) and OB_DCPX (src/dcpx/dcpx_el2.h, the dcpext sessions under Windows) leave the default image alone.
#  A. Default image identity: the default image (USE_CLANG=1 MTFW_NONE=1, no-write) of the series base and of the working tree, both with
#     the same fixed OPENBOOT_VERSION_TAG, built in scratch worktrees, must have the same sha256, and the working tree's default link must
#     hold no dcp_flip / dcpf_ symbol. The base is OB_DCPX_BASE, else 1087ebd (the series base) while it is in the history. If an unrelated
#     change of the default image lands after that base, set OB_DCPX_BASE to a later commit that has it. Without clang, the Python
#     packages of the build (cairosvg) or git history this part is a SKIP, reported as such.
#  B. Makefile refusals: OB_DCP_FLIP=1 without DCP_ZC=1, OB_DCP_VBLANK_PROBE=1 without OB_DCP_FLIP=1 (make -n; no build).
#  C. Every hook of the switch in the shared files is inside `#ifdef OB_DCP_FLIP` (el2_guest.c): no line outside such a block names
#     dcp_flip_ or DCPF_.
#  D. OB_DCPX: (1) Makefile refusals: RELEASE=1, TB_DP_VIDEO=1, DCP_FLIP_WAIT=1, OB_DCP_FLIP_FAST=1 (R-D7), a missing DCP_ZC=1 or OB_DCP_FLIP=1, a
#     value other than 0 / 1; the valid sets, with and without TB_SVC_PWR=1, are not refused. (2) every hook is inside `#ifdef OB_DCPX`: no line
#     of el2_guest.c, dcp_zc.c, dcp_zc.h, dbg/dbg_mon.c, uefi_launch.c outside such a block names the dcpext glue (dcpx_el2_, dcpx_svc_, DCPX_ROUTE, the
#     flip lock hold counter, DCPF_CAP_DISPLAYS). (3) dcpx_el2.c names an MMIO primitive only inside its four guarded accessors (and read32 in
#     u5_line_level, a read), every dpx_* accessor calls check() before its g_* twin, and nothing of it names the flip lock or the flip service
#     (R-D7: the tick drain takes per-session try-locks only). (4) R-D5: uefi_launch.c reserves the four pools before the heap snapshot and
#     before el2_clear_of_window, and attaches after the zero-copy swap; dcpx_attach is called from nowhere but dcpx_el2.c and tbmon_dp.c.
#     (5) the tick hook follows dcp_flip_tick in el2_guest.c; the default link holds no dcpx symbol. (6) W2: the DP_CLK objects are in the link of an
#     OB_DCPX=1 + TB_SVC_PWR=1 image only, not in the default link and not in an OB_DCPX=1 link without TB_SVC_PWR (make -n), nor their symbols in the default image.
#  E. W2: every OBTB_EL2_* DPX / DP_CLK number of win/usb/obtb/core/obtb_el2.h equals the EL2 define (dcpx_svc_core.h, dcp_flip.h, tbsvc.h,
#     tbsvc_dpclk.h, el2_guest_cfg.h): compile-time asserts with the host cc, and a planted wrong number must be caught.
# Usage: check_ob_dcpx.sh   (OB_DCPX_IMAGE=0 skips part A on purpose, reported as a skip)
set -uo pipefail
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../.." && pwd)
fail=0
skipped=()
bad() { echo "check_ob_dcpx: $1" >&2; fail=1; }

# B. refusals
mk() { env -u MAKEFLAGS -u MFLAGS -u MAKELEVEL make -s --no-print-directory -n -C "$root/openboot" USE_CLANG=1 MTFW_NONE=1 "$@" build/openboot.bin 2>&1; }
out=$(mk OB_DCP_FLIP=1)
grep -q 'OB_DCP_FLIP=1 needs DCP_ZC=1' <<<"$out" || bad "OB_DCP_FLIP=1 without DCP_ZC=1 is not refused"
out=$(mk DCP_ZC=1 OB_DCP_VBLANK_PROBE=1)
grep -q 'OB_DCP_VBLANK_PROBE=1 needs OB_DCP_FLIP=1' <<<"$out" || bad "OB_DCP_VBLANK_PROBE=1 without OB_DCP_FLIP=1 is not refused"
out=$(mk DCP_ZC=1 OB_PANEL_BRIGHTNESS=1)
grep -q 'OB_PANEL_BRIGHTNESS=1 needs OB_DCP_FLIP=1' <<<"$out" || bad "OB_PANEL_BRIGHTNESS=1 without OB_DCP_FLIP=1 is not refused"
out=$(mk DCP_ZC=1 OB_DCP_FLIP=1 OB_PANEL_BRIGHTNESS=1)
grep -q 'not allowed\|needs\|must be' <<<"$out" && bad "DCP_ZC=1 OB_DCP_FLIP=1 OB_PANEL_BRIGHTNESS=1 is refused"
out=$(mk DCP_ZC=1 OB_DCP_FLIP=1)
grep -q 'not allowed\|needs\|must be' <<<"$out" && bad "DCP_ZC=1 OB_DCP_FLIP=1 is refused"

# C. hooks inside #ifdef OB_DCP_FLIP
hooks() { # FILE: prints each line naming the flip service outside an #ifdef OB_DCP_FLIP block (nesting counted)
    awk '/^[ \t]*#[ \t]*if/ { depth++; st[depth] = ($0 ~ /^[ \t]*#[ \t]*ifdef[ \t]+OB_DCP_FLIP([ \t]|$)/) ? 1 : 0; next }
         /^[ \t]*#[ \t]*endif/ { if (depth) depth--; next }
         /^[ \t]*#[ \t]*(else|elif)/ { if (depth) st[depth] = 0; next }
         /dcp_flip_|DCPF_/ { ok = 0; for (i = 1; i <= depth; i++) if (st[i]) ok = 1; if (!ok) print FILENAME ":" NR ": " $0 }' "$1"
}
for f in el2_guest.c; do
    o=$(hooks "$root/openboot/src/$f")
    [ -z "$o" ] || { echo "$o" >&2; bad "$f names the flip service outside #ifdef OB_DCP_FLIP"; }
done
tmp=$(mktemp -d)
cleanup() {
    [ -d "$tmp/base" ] && git -C "$root" worktree remove -f "$tmp/base" >/dev/null 2>&1
    [ -d "$tmp/head" ] && git -C "$root" worktree remove -f "$tmp/head" >/dev/null 2>&1
    rm -rf "$tmp"
}
trap cleanup EXIT
printf 'x();\n#ifdef OB_DCP_FLIP\ndcp_flip_tick();\n#endif\ndcp_flip_hvc();\n' >"$tmp/plant.c" # self-test: the last line is outside

# D. OB_DCPX
out=$(mk DCP_ZC=1 OB_DCP_FLIP=1 OB_DCPX=1 RELEASE=1)
grep -q 'OB_DCPX=1 is not allowed in a RELEASE image' <<<"$out" || bad "OB_DCPX=1 RELEASE=1 is not refused"
out=$(mk DCP_ZC=1 OB_DCP_FLIP=1 OB_DCPX=1 TB_DP_VIDEO=1)
grep -q 'OB_DCPX=1 and TB_DP_VIDEO=1 exclude each other' <<<"$out" || bad "OB_DCPX=1 TB_DP_VIDEO=1 is not refused"
out=$(mk OB_DCP_FLIP=1 OB_DCPX=1)
grep -q 'OB_DCP_FLIP=1 needs DCP_ZC=1\|OB_DCPX=1 needs DCP_ZC=1' <<<"$out" || bad "OB_DCPX=1 without DCP_ZC=1 is not refused"
out=$(mk DCP_ZC=1 OB_DCPX=1)
grep -q 'OB_DCPX=1 needs OB_DCP_FLIP=1' <<<"$out" || bad "OB_DCPX=1 without OB_DCP_FLIP=1 is not refused"
out=$(mk DCP_ZC=1 OB_DCP_FLIP=1 OB_DCPX=1 DCP_FLIP_WAIT=1)
grep -q 'OB_DCPX=1 and DCP_FLIP_WAIT=1 exclude each other' <<<"$out" || bad "OB_DCPX=1 DCP_FLIP_WAIT=1 is not refused (R-D7)"
out=$(mk DCP_ZC=1 OB_DCP_FLIP=1 OB_DCP_FLIP_FAST=1 OB_DCPX=1)
grep -q 'OB_DCPX=1 and OB_DCP_FLIP_FAST=1 exclude each other' <<<"$out" || bad "OB_DCPX=1 OB_DCP_FLIP_FAST=1 is not refused (R-D7)"
out=$(mk DCP_ZC=1 OB_DCP_FLIP=1 OB_DCPX=2)
grep -q 'OB_DCPX must be 0 or 1' <<<"$out" || bad "OB_DCPX=2 is not refused"
# OB_DCPX_IRQ (the external DCPs' mailbox interrupt): an unmasked line needs the image's AIC reader (USBPT=1 WLAN_BOOT=1 AGX_GUEST=1) and the latch poll
out=$(mk DCP_ZC=1 OB_DCP_FLIP=1 OB_DCPX=1 OB_DCPX_LATCH=1 OB_DCPX_IRQ=1)
grep -q 'OB_DCPX_IRQ=1 needs USBPT=1 WLAN_BOOT=1 AGX_GUEST=1' <<<"$out" || bad "OB_DCPX_IRQ=1 without an AIC reader is not refused"
out=$(mk DCP_ZC=1 OB_DCP_FLIP=1 OB_DCP_FLIP_IRQ=1)
grep -q 'OB_DCP_FLIP_IRQ=1 needs OB_DCP_FLIP=1 and the image' <<<"$out" || bad "OB_DCP_FLIP_IRQ=1 without an AIC reader is not refused"
out=$(mk OB_DCPX_IRQ=1)
grep -q 'OB_DCPX_IRQ=1 needs OB_DCPX=1 and OB_DCPX_LATCH=1' <<<"$out" || bad "OB_DCPX_IRQ=1 without OB_DCPX=1 is not refused"
# W2c: OB_DCPX_AUTOMODE (needs OB_DCPX=1, never RELEASE, 0 / 1)
out=$(mk OB_DCPX_AUTOMODE=1)
grep -q 'OB_DCPX_AUTOMODE=1 needs OB_DCPX=1' <<<"$out" || bad "OB_DCPX_AUTOMODE=1 without OB_DCPX=1 is not refused"
out=$(mk DCP_ZC=1 OB_DCP_FLIP=1 OB_DCPX=1 OB_DCPX_AUTOMODE=1 RELEASE=1)
grep -q 'OB_DCPX_AUTOMODE=1 is not allowed in a RELEASE image\|OB_DCPX=1 is not allowed in a RELEASE image' <<<"$out" || bad "OB_DCPX_AUTOMODE=1 RELEASE=1 is not refused"
out=$(mk DCP_ZC=1 OB_DCP_FLIP=1 OB_DCPX=1 OB_DCPX_AUTOMODE=2)
grep -q 'OB_DCPX_AUTOMODE must be 0 or 1' <<<"$out" || bad "OB_DCPX_AUTOMODE=2 is not refused"
out=$(mk DCP_ZC=1 OB_DCP_FLIP=1 OB_DCPX=1 OB_DCPX_AUTOMODE=1)
grep -q '\*\*\*' <<<"$out" && bad "DCP_ZC=1 OB_DCP_FLIP=1 OB_DCPX=1 OB_DCPX_AUTOMODE=1 is refused"
# W3 A5: OB_DCPX_LAB_GOP (lab switch: needs OB_DCPX_AUTOMODE=1 and OB_DCPX=1, never RELEASE, 0 / 1)
out=$(mk DCP_ZC=1 OB_DCP_FLIP=1 OB_DCPX=1 OB_DCPX_LAB_GOP=1)
grep -q 'OB_DCPX_LAB_GOP=1 needs OB_DCPX_AUTOMODE=1' <<<"$out" || bad "OB_DCPX_LAB_GOP=1 without OB_DCPX_AUTOMODE=1 is not refused"
out=$(mk OB_DCPX_LAB_GOP=1)
grep -q 'OB_DCPX_LAB_GOP=1 needs OB_DCPX_AUTOMODE=1' <<<"$out" || bad "OB_DCPX_LAB_GOP=1 without OB_DCPX is not refused"
out=$(mk DCP_ZC=1 OB_DCP_FLIP=1 OB_DCPX=1 OB_DCPX_AUTOMODE=1 OB_DCPX_LAB_GOP=1 RELEASE=1)
grep -q 'OB_DCPX_LAB_GOP=1 is not allowed in a RELEASE image\|OB_DCPX=1 is not allowed in a RELEASE image\|OB_DCPX_AUTOMODE=1 is not allowed in a RELEASE image' <<<"$out" || bad "OB_DCPX_LAB_GOP=1 RELEASE=1 is not refused"
out=$(mk DCP_ZC=1 OB_DCP_FLIP=1 OB_DCPX=1 OB_DCPX_AUTOMODE=1 OB_DCPX_LAB_GOP=2)
grep -q 'OB_DCPX_LAB_GOP must be 0 or 1' <<<"$out" || bad "OB_DCPX_LAB_GOP=2 is not refused"
out=$(mk DCP_ZC=1 OB_DCP_FLIP=1 OB_DCPX=1 OB_DCPX_AUTOMODE=1 OB_DCPX_LAB_GOP=1)
grep -q '\*\*\*' <<<"$out" && bad "DCP_ZC=1 OB_DCP_FLIP=1 OB_DCPX=1 OB_DCPX_AUTOMODE=1 OB_DCPX_LAB_GOP=1 is refused"
out=$(mk DCP_ZC=1 OB_DCP_FLIP=1 OB_DCPX=1)
grep -q '\*\*\*' <<<"$out" && bad "DCP_ZC=1 OB_DCP_FLIP=1 OB_DCPX=1 is refused"
out=$(mk DCP_ZC=1 OB_DCP_FLIP=1 OB_DCPX=1 TB_SVC_PWR=1 USBPT_PHY_KICK=0)
grep -q '\*\*\*' <<<"$out" && bad "OB_DCPX=1 with TB_SVC_PWR=1 is refused"
# W2: the DP_CLK call (tbsvc_dpclk*.o, dpclk_allow_t6050.o, dp_phyclk.o) is linked only with OB_DCPX=1 AND TB_SVC_PWR=1: the link command (make -n) of the default
# image and of an OB_DCPX image without TB_SVC_PWR names none of them, that of the Windows set names all four
mkb() { mk -B "$@"; } # -B: the commands of a full build, whatever is built already
dpclk_objs='tbsvc/tbsvc_dpclk\.o|tbsvc/tbsvc_dpclk_el2\.o|soc/t6050/dpclk_allow_t6050\.o|tbcore/dp_phyclk\.o'
out=$(mkb)
grep -qE "$dpclk_objs" <<<"$out" && bad "the default link names a DP_CLK object"
out=$(mkb DCP_ZC=1 OB_DCP_FLIP=1 OB_DCPX=1)
grep -qE "$dpclk_objs" <<<"$out" && bad "an OB_DCPX=1 link without TB_SVC_PWR=1 names a DP_CLK object"
out=$(mkb DCP_ZC=1 OB_DCP_FLIP=1 OB_DCPX=1 TB_SVC_PWR=1 USBPT=1 USBPT_PHY_KICK=0)
for o in tbsvc/tbsvc_dpclk.o tbsvc/tbsvc_dpclk_el2.o soc/t6050/dpclk_allow_t6050.o tbcore/dp_phyclk.o; do
    grep -qF "$o" <<<"$out" || bad "the OB_DCPX=1 TB_SVC_PWR=1 link does not name $o"
done

# hooks inside #ifdef OB_DCPX (generic form of hooks(): the ifdef name and the pattern are arguments)
ifdef_hooks() { # FILE IFDEF REGEX: lines matching REGEX outside an #ifdef IFDEF block (nesting counted)
    awk -v name="$2" -v re="${3//\\/\\\\}" '/^[ \t]*#[ \t]*if/ { depth++; st[depth] = ($0 ~ ("^[ \t]*#[ \t]*ifdef[ \t]+" name "([ \t]|$)")) ? 1 : 0; next }
         /^[ \t]*#[ \t]*endif/ { if (depth) depth--; next }
         /^[ \t]*#[ \t]*(else|elif)/ { if (depth) st[depth] = 0; next }
         $0 ~ re { ok = 0; for (i = 1; i <= depth; i++) if (st[i]) ok = 1; if (!ok) print FILENAME ":" NR ": " $0 }' "$1"
}
glue_re='dcpx_el2_|dcpx_svc_|DCPX_ROUTE|dcpx_req|dcp_flip_lock_hold|DCPF_CAP_DISPLAYS|dcpx_gate|dcpx_hide_|el2_guest_hide'
for f in el2_guest.c dcp_zc.c dcp_zc.h dbg/dbg_mon.c uefi_launch.c; do
    o=$(ifdef_hooks "$root/openboot/src/$f" OB_DCPX "$glue_re")
    [ -z "$o" ] || { echo "$o" >&2; bad "$f names the dcpext glue outside #ifdef OB_DCPX"; }
done
# the one place the lock-hold macros are defined is inside the switch too, and their no-op form is the else branch of that block (checked by the default image identity)

# dcpx_el2.c: the allow-checked accessors
el2c=$root/openboot/src/dcpx/dcpx_el2.c
sripc() { sed -e 's://.*$::' -e 's:/\*.*\*/::g' "$1"; }
fnof() { # FILE REGEX: "function:line" of each match (a top-level function starts at column 0)
    awk -v re="${2//\\/\\\\}" '/^[a-z].*\(/ && !/;[ \t]*$/ { fn = $0; sub(/\(.*/, "", fn); n = split(fn, w, /[ \t*]+/); fn = w[n] }
                    { line = $0; sub(/\/\/.*$/, "", line); gsub(/\/\*[^*]*\*\//, "", line); if (line ~ re) print fn ":" NR }' "$1"
}
prims='(^|[^>.a-zA-Z0-9_])(read32|write32|read64|write64|set32|clear32|mask32|poll32|writeread32|writeread64|read16|write16|read8|write8)[ \t]*\('
while IFS= read -r m; do
    fn=${m%%:*}
    case "$fn" in g_rd32 | g_wr32 | g_rd64 | g_wr64 | u5_line_level) ;; *) bad "dcpx_el2.c: an MMIO primitive outside the guarded accessors ($m)" ;; esac
done < <(fnof "$el2c" "$prims")
o=$(fnof "$el2c" '(^|[^>.a-zA-Z0-9_])(write32|write64|set32|clear32|mask32|writeread32|writeread64|write16|write8)[ \t]*\(' | grep -v '^g_wr32:\|^g_wr64:')
[ -z "$o" ] || bad "dcpx_el2.c: a write primitive outside g_wr32 / g_wr64 ($o)"
o=$(fnof "$el2c" '(^|[^>.a-zA-Z0-9_])(read32|read64)[ \t]*\(' | grep -c '^u5_line_level:')
[ "$o" = 1 ] || bad "dcpx_el2.c: u5_line_level must hold exactly one register read (found $o)"
for w in rd32 wr32 rd64 wr64; do
    o=$(fnof "$el2c" "(^|[^a-zA-Z0-9_])g_$w[ \\t]*\\(" | grep -v "^g_$w:" | grep -v "^dpx_$w:" | { [ "$w" = rd64 ] && grep -v '^dram_rd64:' || cat; })
    [ -z "$o" ] || bad "dcpx_el2.c: g_$w is called outside dpx_$w ($o)"
    body=$(awk -v f="dpx_$w" '$0 ~ "^static int " f "\\(" { on = 1 } on { print } on && /^}/ { exit }' "$el2c")
    grep -q 'check(pa, [48], TBSVC_ACC_[RW])' <<<"$body" || bad "dcpx_el2.c: dpx_$w does not call check() first"
    [ "$(grep -n 'check(' <<<"$body" | head -1 | cut -d: -f1)" -lt "$(grep -n "g_$w(" <<<"$body" | head -1 | cut -d: -f1)" ] || bad "dcpx_el2.c: dpx_$w accesses before the check"
done
grep -q 'dcpx_access_check(pa, len, acc, NULL)' "$el2c" || bad "dcpx_el2.c: check() does not use dcpx_access_check"
o=$(sripc "$el2c" | grep -nE 'flip_lock([^_]|$)|dcp_flip_hvc|dcp_flip_tick|spin_lock\(&flip|dcp_zc_run')
[ -z "$o" ] || { echo "$o" >&2; bad "dcpx_el2.c names the flip service or its lock (R-D7: the dcpext tick takes per-session try-locks only)"; }
o=$(sripc "$el2c" | grep -nE '(^|[^_a-z])spin_lock[ \t]*\(')
[ -z "$o" ] || { echo "$o" >&2; bad "dcpx_el2.c waits on a lock (spin_lock): only try-locks are allowed in the tick path"; }

# W2: the AP -> DCP post, its result and the deferred reply are driven from the tick path only (tick_link, whose only caller is sess_visit: the tick, the mailbox interrupt and the visit behind a SHOW); the
# tick path (dcpx_el2_tick, tick_link, link_sync, rl) and the HVC entries (dcpx_el2_ext, dcpx_el2_svc) hold no printf / puts / console call and no wait
o=$(fnof "$el2c" '(^|[^a-z_])(dcpx_port_post|dcpx_port_result|dcpx_port_abandon|dcpx_call_finish)[ \t]*\(' | cut -d: -f1 | sort -u | grep -vx 'tick_link')
[ -z "$o" ] || bad "dcpx_el2.c: dcpx_port_post / dcpx_port_result / dcpx_call_finish called outside tick_link ($o)"
# W2c: the iBoot-interface post functions are called from the tick glue only (tick_mode), and the mode machine's start only inside #ifdef OB_DCPX_AUTOMODE
o=$(fnof "$el2c" '(^|[^a-z_])(dcpx_ib_post|dcpx_ib_post_layer|dcpx_ib_result|dcpx_ib_rx|dcpx_ib_abandon|dcpx_ib_lists)[ \t]*\(' | cut -d: -f1 | sort -u | grep -vx 'tick_mode' | grep -vx 'tick_xflip' | grep -vx 'xf_swap')
[ -z "$o" ] || bad "dcpx_el2.c: a dcpx_ib_* function is called outside tick_mode / tick_xflip / xf_swap ($o)"
[ "$(fnof "$el2c" '(^|[^a-z_])dcpx_ib_post[ \t]*\(' | grep -c '^tick_mode:')" = 1 ] || bad "dcpx_el2.c: tick_mode does not post (dcpx_ib_post)"
o=$(grep -rn 'dcpx_ib_[a-z]*[ \t]*(' "$root/openboot/src" --include=*.c | grep -v 'dcpx/dcpx.c:' | grep -v 'dcpx/dcpx_el2.c:' || true)
[ -z "$o" ] || { echo "$o" >&2; bad "a dcpx_ib_* function is called outside dcpx_el2.c"; }
# W3 A3: the no-wait DART primitives, the slot ranges and the layer post are called only from the glue (dcpx_el2.c); dcpx.c defines them
o=$(grep -rnE '(^|[^a-z_])(dcpx_dart_(map_nw|unmap_nw|flush_post|flush_busy|probe)|dcpx_slots_set|dcpx_ib_post_layer|dcpx_leaf_(map|unmap|probe))[ \t]*\(' "$root/openboot/src" --include=*.c | grep -v 'dcpx/dcpx.c:' | grep -v 'dcpx/dcpx_el2.c:' | grep -v 'dcpx/dcpx_leaf.c:' || true)
[ -z "$o" ] || { echo "$o" >&2; bad "a W3 DART primitive / slot function is called outside dcpx_el2.c"; }
[ "$(grep -cE '(^|[^a-z_])dcpx_leaf_(map|unmap|probe)[ \t]*\(' "$root/openboot/src/dcpx/dcpx.c")" = 3 ] || bad "dcpx.c: dcpx_leaf_map / unmap / probe must each have exactly one call (the nw primitives)"
# W3 A4 (orchestrator-approved change of this check): the mode machine has exactly TWO starts, both inside tick_mode (the tick, under the session lock): the AUTOMODE
# edge (inside #ifdef OB_DCPX_AUTOMODE) and the guest's SET_MODE request, which the HVC only records (dcpx_xf_request_mode) and the tick starts. Never from an
# HVC function (dcpx_el2_ext, xf_hvc, dcpx_el2_svc), never from another function, and exactly one of the two outside the AUTOMODE ifdef.
o=$(ifdef_hooks "$el2c" OB_DCPX_AUTOMODE '(^|[^a-z_])dcpx_mm_start[ \t]*\(')
[ "$(grep -c . <<<"$o")" = 1 ] && [ -n "$o" ] || bad "dcpx_el2.c: exactly one dcpx_mm_start (the guest request's) must lie outside #ifdef OB_DCPX_AUTOMODE (found: ${o:-none})"
[ "$(grep -c 'dcpx_mm_start[ \t]*(' "$el2c")" = 2 ] || bad "dcpx_el2.c: dcpx_mm_start must have exactly two calls (the AUTOMODE start and the guest request's)"
o=$(fnof "$el2c" '(^|[^a-z_])dcpx_mm_start[ \t]*\(' | cut -d: -f1 | sort | uniq -c | tr -s ' ')
[ "$o" = " 2 tick_mode" ] || bad "dcpx_el2.c: both dcpx_mm_start calls must be inside tick_mode (found: $o)"
o=$(grep -rn 'dcpx_mm_start[ \t]*(' "$root/openboot/src" --include=*.c | grep -v 'dcpx/dcpx_svc_core.c:' | grep -v 'dcpx/dcpx_el2.c:' || true)
[ -z "$o" ] || { echo "$o" >&2; bad "dcpx_mm_start is called outside dcpx_el2.c"; }
printf 'x();\n#ifdef OB_DCPX_AUTOMODE\ndcpx_mm_start();\n#endif\ndcpx_mm_start();\n' >"$tmp.plantm.c" # self-test: the last line is outside
[ -n "$(ifdef_hooks "$tmp.plantm.c" OB_DCPX_AUTOMODE '(^|[^a-z_])dcpx_mm_start[ \t]*\(')" ] || bad "self-test: dcpx_mm_start outside #ifdef OB_DCPX_AUTOMODE was not found"
rm -f "$tmp.plantm.c"
printf 'static void tick_mode(void) { dcpx_mm_start(); }\nstatic s32 xf_hvc(void) { dcpx_mm_start(); }\n' >"$tmp.plantm2.c" # self-test: a start from an HVC function is found
[ "$(fnof "$tmp.plantm2.c" '(^|[^a-z_])dcpx_mm_start[ \t]*\(' | cut -d: -f1 | sort | uniq -c | tr -s ' ')" != " 2 tick_mode" ] || bad "self-test: a dcpx_mm_start outside tick_mode was not found"
rm -f "$tmp.plantm2.c"
# W3 A4: who calls what in dcpx_el2.c. The no-wait DART primitives only from the map job's ops (xo_*, run by dcpx_mapjob_step in tick_xflip), the job step and the
# flip-core open / close and job effect only from the tick (tick_xflip, xf_job_done), the answers of MAP / UNMAP / SHOW / GATE only from xf_hvc (the HVC), the
# slot array and the window probe only from attach_one
o=$(fnof "$el2c" '(^|[^a-z_])dcpx_dart_(map_nw|unmap_nw|flush_post|flush_busy|probe)[ \t]*\(' | cut -d: -f1 | sort -u | grep -vxE 'xo_map|xo_unmap|xo_flush_post|xo_flush_busy|xo_probe')
[ -z "$o" ] || bad "dcpx_el2.c: a no-wait DART primitive is called outside the map job's ops xo_* ($o)"
o=$(fnof "$el2c" '(^|[^a-z_])(dcpx_mapjob_step|dcpx_xf_sync|dcpx_xf_job_finish)[ \t]*\(' | cut -d: -f1 | sort -u | grep -vxE 'tick_xflip|xf_job_done')
[ -z "$o" ] || bad "dcpx_el2.c: dcpx_mapjob_step / dcpx_xf_sync / dcpx_xf_job_finish called outside the tick ($o)"
o=$(fnof "$el2c" '(^|[^a-z_])(dcpx_svc_map|dcpx_svc_unmap|dcpx_svc_show|dcpx_svc_gate)[ \t]*\(' | cut -d: -f1 | sort -u | grep -vx 'xf_hvc' | grep -vx 'lab_gop')
[ -z "$o" ] || bad "dcpx_el2.c: dcpx_svc_map / unmap / show / gate called outside xf_hvc ($o)"
# W3 A5 (lab): the one other caller of dcpx_svc_map / dcpx_svc_show is lab_gop, only map and show (never unmap / gate), lab_gop exists only inside
# #ifdef OB_DCPX_LAB_GOP, is called from tick_xflip once, and the switch is named only in dcpx_el2.c / .h, el2_guest.c and uefi_launch.c
o=$(fnof "$el2c" '(^|[^a-z_])(dcpx_svc_unmap|dcpx_svc_gate)[ \t]*\(' | cut -d: -f1 | sort -u | grep -x 'lab_gop')
[ -z "$o" ] || bad "dcpx_el2.c: lab_gop calls dcpx_svc_unmap / gate"
[ "$(grep -cE '(^|[^a-z_])lab_gop[ \t]*\(' "$el2c")" = 2 ] || bad "dcpx_el2.c: lab_gop must have exactly one definition and one call"
o=$(fnof "$el2c" '(^|[^a-z_])lab_gop[ \t]*\(' | cut -d: -f1 | sort -u | grep -vx 'tick_xflip' | grep -vx 'lab_gop')
[ -z "$o" ] || bad "dcpx_el2.c: lab_gop is called outside tick_xflip ($o)"
o=$(ifdef_hooks "$el2c" OB_DCPX_LAB_GOP '(^|[^a-z_])(lab_gop|lab_stop|g_lab|g_labs|dcpx_el2_lab_gop_[a-z]*)([^a-z_]|$)')
[ -z "$o" ] || { echo "$o" >&2; bad "dcpx_el2.c: lab code outside #ifdef OB_DCPX_LAB_GOP"; }
for f in el2_guest.c uefi_launch.c; do
    o=$(ifdef_hooks "$root/openboot/src/$f" OB_DCPX_LAB_GOP 'dcpx_el2_lab_gop_')
    [ -z "$o" ] || { echo "$o" >&2; bad "$f: dcpx_el2_lab_gop_* outside #ifdef OB_DCPX_LAB_GOP"; }
done
o=$(grep -rln 'OB_DCPX_LAB_GOP' "$root/openboot/src" | sed "s:$root/openboot/src/::" | sort | tr '\n' ' ')
[ "$o" = "dcpx/dcpx_el2.c dcpx/dcpx_el2.h el2_guest.c uefi_launch.c " ] || bad "OB_DCPX_LAB_GOP is named in unexpected files ($o)"
printf 'x();\n#ifdef OB_DCPX_LAB_GOP\nlab_gop();\n#endif\nlab_gop();\n' >"$tmp.plantl.c" # self-test: the last line is outside
[ -n "$(ifdef_hooks "$tmp.plantl.c" OB_DCPX_LAB_GOP '(^|[^a-z_])lab_gop[ \t]*\(')" ] || bad "self-test: lab_gop outside #ifdef OB_DCPX_LAB_GOP was not found"
rm -f "$tmp.plantl.c"
printf 'static void lab_gop(void) { dcpx_svc_gate(); }\n' >"$tmp.plantl2.c" # self-test: a gate call from lab_gop is found
[ -n "$(fnof "$tmp.plantl2.c" '(^|[^a-z_])(dcpx_svc_unmap|dcpx_svc_gate)[ \t]*\(' | cut -d: -f1 | sort -u | grep -x 'lab_gop')" ] || bad "self-test: a gate call in lab_gop was not found"
rm -f "$tmp.plantl2.c"
o=$(fnof "$el2c" '(^|[^a-z_])(dcpx_slots_set|dcpx_slot_window_probe)[ \t]*\(' | cut -d: -f1 | sort -u | grep -vx 'attach_one')
[ -z "$o" ] || bad "dcpx_el2.c: dcpx_slots_set / dcpx_slot_window_probe called outside attach_one ($o)"
[ "$(fnof "$el2c" '(^|[^a-z_])dcpx_xf_request_mode[ \t]*\(' | cut -d: -f1 | sort -u)" = dcpx_el2_ext ] || bad "dcpx_el2.c: dcpx_xf_request_mode (the guest's SET_MODE record) must be called from dcpx_el2_ext only"
# the HVC functions call no ib / DART / job primitive at all
o=$(fnof "$el2c" '(^|[^a-z_])(dcpx_ib_[a-z_]*|dcpx_dart_[a-z_]*|dcpx_mapjob_step|dcpx_port_post|dcpx_leaf_[a-z]*)[ \t]*\(' | cut -d: -f1 | sort -u | grep -xE 'dcpx_el2_ext|xf_hvc|dcpx_el2_svc|map_rule')
[ -z "$o" ] || bad "dcpx_el2.c: an HVC function calls an iBoot post, a DART primitive or the job step ($o)"
printf 'static void xf_hvc(void) { dcpx_ib_post(); }\nstatic void tick_xflip(void) { dcpx_ib_post(); }\n' >"$tmp.planth.c" # self-test: `xf_hvc` is an HVC function
[ -n "$(fnof "$tmp.planth.c" '(^|[^a-z_])(dcpx_ib_[a-z_]*|dcpx_dart_[a-z_]*|dcpx_mapjob_step)[ \t]*\(' | cut -d: -f1 | sort -u | grep -xE 'dcpx_el2_ext|xf_hvc|dcpx_el2_svc|map_rule')" ] || bad "self-test: an iBoot post in an HVC function was not found"
rm -f "$tmp.planth.c"
[ "$(fnof "$el2c" '(^|[^a-z_])dcpx_port_post[ \t]*\(' | grep -c '^tick_link:')" = 1 ] || bad "dcpx_el2.c: tick_link does not post (dcpx_port_post)"
o=$(fnof "$el2c" '(^|[^a-z_])(tick_link|tick_mode|tick_xflip)[ \t]*\(' | cut -d: -f1 | sort -u | grep -vx 'tick_link' | grep -vx 'tick_mode' | grep -vx 'tick_xflip' | grep -vx 'sess_visit')
[ -z "$o" ] || bad "dcpx_el2.c: tick_link / tick_mode is called from outside sess_visit ($o)"
o=$(fnof "$el2c" '(^|[^a-z_])(printf|puts|putchar|debug_printf|iodev_console_write|udelay|mdelay|poll32|spin_lock|malloc|free)[ \t]*\(' |
    cut -d: -f1 | sort -u | grep -xE 'dcpx_el2_tick|sess_visit|irq_rearm|mbox_empty|dcpx_el2_irq_event|dcpx_el2_kick|tick_link|tick_mode|tick_xflip|xf_[a-z_]*|xo_[a-z_]*|hot_update|ev_note|map_rule|view_of|mode_log|ms_since_bind|link_sync|rl|note_bind|dcpx_el2_ext|dcpx_el2_svc|dcpx_el2_dpx_bound|fwd_answer|tun_up_fwd|port_has_dp_line|drop_undeferred|dp_event|dcpx_el2_dpev_ack|dcpx_el2_set_dp_ports|dcpx_el2_note_raised')
[ -z "$o" ] || bad "dcpx_el2.c: a print, wait or allocation in the tick path or the HVC entries ($o)"
printf 'static void tick_link(void) { dcpx_port_post(); }\nstatic void other(void) { dcpx_port_post(); }\n' >"$tmp.plantp.c" # self-test: `other` is outside
[ "$(fnof "$tmp.plantp.c" '(^|[^a-z_])dcpx_port_post[ \t]*\(' | cut -d: -f1 | sort -u | grep -vxc 'tick_link')" = 1 ] || bad "self-test: dcpx_port_post outside tick_link was not found"
rm -f "$tmp.plantp.c"
# W2b: the glue (dcpx_el2.c) never calls the vGIC (the vGIC lock waits: el2_guest.c raises and lowers the DP line); dcpx_el2_dpev_ack is called from the
# ROUTE_SVC case of el2_guest.c only; the DP INTID is read only by el2_guest.c, tbsvc_irq_el2 and tbsvc_irq (which makes it)
o=$(sripc "$el2c" | grep -nE 'el2_vgic_|vgic_|tbsvc_irq_el2_dp_intid')
[ -z "$o" ] || { echo "$o" >&2; bad "dcpx_el2.c names the vGIC or the DP INTID (W2b: no vGIC call inside dcpx_el2.o)"; }
o=$(grep -rn 'dcpx_el2_dpev_ack[ \t]*(' "$root/openboot/src" --include=*.c | grep -v 'dcpx/dcpx_el2.c:' | grep -v 'el2_guest.c:' || true)
[ -z "$o" ] || { echo "$o" >&2; bad "dcpx_el2_dpev_ack is called outside el2_guest.c"; }
[ "$(grep -c 'dcpx_el2_dpev_ack(' "$root/openboot/src/el2_guest.c")" = 1 ] && grep -B25 'dcpx_el2_dpev_ack(' "$root/openboot/src/el2_guest.c" | grep -q 'DCPX_OP_DPX_EV_ACK' ||
    bad "el2_guest.c: dcpx_el2_dpev_ack is not called once, under the DPX_EV_ACK op of the SVC route"
o=$(grep -rn 'tbsvc_irq_el2_dp_intid[ \t]*(' "$root/openboot/src" --include=*.c | grep -v 'tbsvc/tbsvc_irq_el2.c:' | grep -v 'el2_guest.c:' || true)
[ -z "$o" ] || { echo "$o" >&2; bad "tbsvc_irq_el2_dp_intid is read outside el2_guest.c"; }
printf 'static void f(void) { el2_vgic_spi_line_now(1, true); }\n' >"$tmp.plantv.c" # self-test: a vGIC call in the glue is found
[ -n "$(sripc "$tmp.plantv.c" | grep -nE 'el2_vgic_|vgic_')" ] || bad "self-test: a vGIC call in dcpx_el2.c was not found"
rm -f "$tmp.plantv.c"
# every tick-path function added in W2b is under the no-print / no-wait list above
# the HVC route in el2_guest.c passes the SVC route (display 0 DPX_TUNNEL) to the glue, inside the OB_DCPX block
grep -q 'case DCPX_ROUTE_SVC:' "$root/openboot/src/el2_guest.c" && grep -q 'dcpx_el2_svc(&rq, f->x\[2\], f->x\[3\], out)' "$root/openboot/src/el2_guest.c" || bad "el2_guest.c: the OB_DCPX HVC route does not pass ROUTE_SVC to dcpx_el2_svc"

# R-D5 and the attach order in uefi_launch.c
ul=$root/openboot/src/uefi_launch.c
ln() { grep -n "$1" "$ul" | head -1 | cut -d: -f1; }
l_res=$(ln 'dcpx_el2_reserve(fd_base, g_win)')
l_snap=$(ln 'u64 heap_end = (u64)heapblock_alloc(0);')
l_clr=$(ln 'rc = el2_clear_of_window(fd_base, g_win);')
l_swap=$(ln 'int sw = edk2_zc_swap(')
l_att=$(ln 'dcpx_el2_attach_all(forbid, dcpx_forbid(fd_base, forbid));')
if [ -z "$l_res" ] || [ -z "$l_snap" ] || [ -z "$l_clr" ] || [ -z "$l_swap" ] || [ -z "$l_att" ]; then
    bad "uefi_launch.c: a landmark of the R-D5 order is missing (reserve '$l_res', snapshot '$l_snap', clear '$l_clr', swap '$l_swap', attach '$l_att')"
else
    [ "$l_res" -lt "$l_snap" ] && [ "$l_res" -lt "$l_clr" ] || bad "uefi_launch.c: the dcpext pools are not reserved before the heap snapshot and the window check (R-D5)"
    [ "$l_att" -gt "$l_swap" ] || bad "uefi_launch.c: the dcpext attach does not follow the zero-copy swap"
fi
o=$(grep -rn 'dcpx_attach[ \t]*(' "$root/openboot/src" --include=*.c | grep -v 'dcpx/dcpx.c:' | grep -v 'dcpx/dcpx_el2.c:' | grep -v 'soc/t6050/tbmon_dp.c:' | grep -v 'dcpx_attached')
[ -z "$o" ] || { echo "$o" >&2; bad "dcpx_attach is called outside dcpx_el2.c and tbmon_dp.c"; }
# the tick hook follows the flip tick
eg=$root/openboot/src/el2_guest.c
t1=$(grep -n 'dcp_flip_tick()' "$eg" | head -1 | cut -d: -f1); t2=$(grep -n 'dcpx_el2_tick();' "$eg" | head -1 | cut -d: -f1)
[ -n "$t1" ] && [ -n "$t2" ] && [ "$t2" -gt "$t1" ] || bad "el2_guest.c: dcpx_el2_tick does not follow dcp_flip_tick in the vCPU tick"
printf 'x();\n#ifdef OB_DCPX\ndcpx_el2_tick();\n#endif\ndcpx_el2_tick();\n' >"$tmp.plantd.c" # self-test: the last line is outside
[ -n "$(ifdef_hooks "$tmp.plantd.c" OB_DCPX "$glue_re")" ] || bad "self-test: a dcpx_el2_ call outside #ifdef OB_DCPX was not found"
rm -f "$tmp.plantd.c"
[ -n "$(hooks "$tmp/plant.c")" ] || bad "self-test: a dcp_flip call outside #ifdef OB_DCP_FLIP was not found"

# A. default image identity
build_default() { # DIR: the default image of the tree at DIR; prints its sha256
    (cd "$1/openboot" && env -u MAKEFLAGS -u MFLAGS -u MAKELEVEL OPENBOOT_VERSION_TAG=ob-dcpx-check make -s -j"$(nproc)" USE_CLANG=1 MTFW_NONE=1 \
        build/openboot.bin >"$1.log" 2>&1) || return 1
    sha256sum "$1/openboot/build/openboot.bin" | awk '{print $1}'
}
if [ "${OB_DCPX_IMAGE:-1}" = 0 ]; then
    skipped+=("default image identity: OB_DCPX_IMAGE=0")
elif ! command -v clang >/dev/null 2>&1 || ! python3 -c 'import cairosvg' >/dev/null 2>&1 || ! git -C "$root" rev-parse HEAD >/dev/null 2>&1; then
    skipped+=("default image identity: no clang, no cairosvg in the first python3, or no git history")
else
    base=${OB_DCPX_BASE:-}
    if [ -z "$base" ] && git -C "$root" merge-base --is-ancestor 1087ebd HEAD 2>/dev/null; then
        base=1087ebd
    fi
    if [ -z "$base" ]; then
        skipped+=("default image identity: no series base (1087ebd is not in the history; set OB_DCPX_BASE)")
    elif ! git -C "$root" worktree add -f --detach "$tmp/base" "$base" >/dev/null 2>&1 ||
         ! git -C "$root" worktree add -f --detach "$tmp/head" HEAD >/dev/null 2>&1; then
        bad "cannot make the scratch worktrees"
    else
        # the working tree: HEAD plus the tracked changes and the untracked files
        git -C "$root" diff HEAD --binary | (cd "$tmp/head" && git apply --allow-empty) || bad "cannot apply the working-tree diff"
        (cd "$root" && git ls-files --others --exclude-standard -z) | while IFS= read -r -d '' f; do
            mkdir -p "$tmp/head/$(dirname "$f")" && cp "$root/$f" "$tmp/head/$f"
        done
        sb=$(build_default "$tmp/base") || bad "the default image of the base $base does not build (see $tmp/base.log)"
        sh=$(build_default "$tmp/head") || bad "the default image of the working tree does not build"
        if [ -n "${sb:-}" ] && [ -n "${sh:-}" ]; then
            if [ "$sb" = "$sh" ]; then
                echo "check_ob_dcpx: default image identical to base ${base:0:12}: $sh"
            else
                bad "default image differs from base ${base:0:12}: base $sb, working tree $sh"
            fi
            nm=${LLVM_NM:-llvm-nm}
            if command -v "$nm" >/dev/null 2>&1 && [ -f "$tmp/head/openboot/build/openboot-raw.elf" ]; then
                syms=$("$nm" "$tmp/head/openboot/build/openboot-raw.elf" | grep -E ' (dcp_flip|dcpf_|dcpx_|DCPX|dpclk_|tbsvc_dpclk|tb_dp_phyclk|tb_dp_pclk)' || true)
                [ -z "$syms" ] || bad "the default link holds OB_DCP_FLIP / OB_DCPX symbols: $(head -3 <<<"$syms" | tr '\n' ' ')"
            else
                skipped+=("default link symbols: no llvm-nm or no openboot-raw.elf")
            fi
        fi
    fi
fi

# E. W2: every DPX / DP_CLK number of the Windows driver wrapper (win/usb/obtb/core/obtb_el2.h) equals the EL2 define (compile-time asserts, host cc)
cc=${CC:-cc}
cat >"$tmp/numcheck.c" <<'EOC'
#ifndef EL2_HVC_FID_DCP_FLIP
#error "the DCP_FLIP FID was not passed"
#endif
#include "dcpx/dcpx_svc_core.h"
#include "tbsvc/tbsvc.h"
#include "tbsvc/tbsvc_dpclk.h"
#include "../../win/usb/obtb/core/obtb_el2.h"
#define EQ(a, b) _Static_assert((long long)(a) == (long long)(b), #a " != " #b)
EQ(OBTB_EL2_FID_DCP_FLIP, EL2_HVC_FID_DCP_FLIP);
EQ(OBTB_EL2_FID_DPCLK, TBSVC_FID(TBSVC_CALL_DPCLK));
EQ(OBTB_EL2_DPX_OP_PROBE, DCPF_OP_PROBE);
EQ(OBTB_EL2_DPX_OP_TUNNEL, DCPX_OP_DPX_TUNNEL);
EQ(OBTB_EL2_DPX_OP_CALL_GET, DCPX_OP_DPX_CALL_GET);
EQ(OBTB_EL2_DPX_OP_REPLY, DCPX_OP_DPX_REPLY);
EQ(OBTB_EL2_DPX_OP_EV_ACK, DCPX_OP_DPX_EV_ACK);
EQ(OBTB_EL2_DPX_TUN_FLAG_FWD, DCPX_TUN_FLAG_FWD);
EQ(OBTB_EL2_DPX_LF_TRAIN, DCPX_LF_TRAIN);
EQ(OBTB_EL2_DPX_CAP_DISPLAYS, DCPF_CAP_DISPLAYS);
EQ(OBTB_EL2_DPX_PROBE_BOUND, DCPX_PROBE_BOUND);
EQ(OBTB_EL2_DPX_PROBE_STAGE_SHIFT, DCPX_PROBE_STAGE_SHIFT);
EQ(OBTB_EL2_DPX_TUN_PORT_SHIFT, DCPX_TUN_PORT_SHIFT);
EQ(OBTB_EL2_DPX_TUN_K_SHIFT, DCPX_TUN_K_SHIFT);
EQ(OBTB_EL2_DPX_TUN_DIR_SHIFT, DCPX_TUN_DIR_SHIFT);
EQ(OBTB_EL2_DPX_TUN_FLAGS_SHIFT, DCPX_TUN_FLAGS_SHIFT);
EQ(OBTB_EL2_DPX_NDISPLAYS, DCPX_NSESS);
EQ(OBTB_EL2_DPX_OK, DCPF_OK);
EQ(OBTB_EL2_DPX_E_NOSYS, DCPF_E_NOT_SUPPORTED);
EQ(OBTB_EL2_DPX_E_INVALID, DCPF_E_INVALID);
EQ(OBTB_EL2_DPX_E_BUSY, DCPF_E_BUSY);
EQ(OBTB_EL2_DPX_E_NO_SESSION, DCPF_E_NO_SESSION);
EQ(OBTB_EL2_DPX_E_NO_PIPE, DCPF_E_NO_PIPE);
EQ(OBTB_EL2_DPX_ST_ATTACHED, DCPX_ST_ATTACHED);
EQ(OBTB_EL2_DPX_ST_LINKED, DCPX_ST_LINKED);
EQ(OBTB_EL2_DPX_ST_MODESET, DCPX_ST_MODESET);
EQ(OBTB_EL2_DPX_ST_DEAD, DCPX_ST_DEAD);
EQ(OBTB_EL2_DPX_LK_IDLE, DCPX_LK_IDLE);
EQ(OBTB_EL2_DPX_LK_VALIDATE, DCPX_LK_VALIDATE);
EQ(OBTB_EL2_DPX_LK_CONNECT, DCPX_LK_CONNECT);
EQ(OBTB_EL2_DPX_LK_REQUEST, DCPX_LK_REQUEST);
EQ(OBTB_EL2_DPX_LK_LINKING, DCPX_LK_LINKING);
EQ(OBTB_EL2_DPX_LK_LINKED, DCPX_LK_LINKED);
EQ(OBTB_EL2_DPX_LK_RELEASING, DCPX_LK_RELEASING);
EQ(OBTB_EL2_DPX_LK_FAILED, DCPX_LK_FAILED);
EQ(OBTB_EL2_DPCLK_QUERY, TBSVC_DPCLK_QUERY);
EQ(OBTB_EL2_DPCLK_SET, TBSVC_DPCLK_SET);
EQ(OBTB_EL2_DPCLK_STATUS, TBSVC_DPCLK_STATUS);
int main(void) { return 0; }
EOC
if command -v "$cc" >/dev/null 2>&1; then
    # el2_guest_cfg.h needs the build's dbg_cfg.h, so its FID is read from the line and passed as a define
    fid=$(sed -n 's/^#define EL2_HVC_FID_DCP_FLIP[ \t]*\(0x[0-9A-Fa-f]*U\).*/\1/p' "$root/openboot/src/el2_guest_cfg.h")
    [ -n "$fid" ] || bad "EL2_HVC_FID_DCP_FLIP not found in el2_guest_cfg.h"
    o=$("$cc" -DEL2_HVC_FID_DCP_FLIP="$fid" -std=gnu11 -fsyntax-only -I"$root/openboot/src" -I"$root/openboot/src/dcpx" -I"$root/openboot/src/tbsvc" -I"$here" "$tmp/numcheck.c" 2>&1)
    [ -z "$o" ] || { echo "$o" | head -8 >&2; bad "an OBTB_EL2_ DPX / DP_CLK number differs from the EL2 define (win/usb/obtb/core/obtb_el2.h)"; }
    # self-test: a wrong number must be caught
    printf '#include "../../win/usb/obtb/core/obtb_el2.h"\n_Static_assert(OBTB_EL2_FID_DCP_FLIP == EL2_HVC_FID_DCP_FLIP + 1, "plant");\n' >"$tmp/numplant.c"
    "$cc" -DEL2_HVC_FID_DCP_FLIP="${fid:-0}" -std=gnu11 -fsyntax-only -I"$root/openboot/src" -I"$root/openboot/src/dcpx" -I"$root/openboot/src/tbsvc" -I"$here" "$tmp/numplant.c" >/dev/null 2>&1 && bad "self-test: a planted wrong number was not caught"
else
    skipped+=("part E (DPX numbers): no host cc")
fi

for s in "${skipped[@]}"; do echo "SKIP check_ob_dcpx: $s"; done
if [ $fail = 0 ]; then
    echo "check_ob_dcpx: PASS (refusals, #ifdef OB_DCP_FLIP / OB_DCPX hooks, dcpx_el2 accessors, R-D5 order${skipped:+; part skipped})"
fi
exit $fail
