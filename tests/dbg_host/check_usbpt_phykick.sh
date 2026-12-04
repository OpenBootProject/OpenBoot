#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# The USBPT_PHY_KICK shim (el2_usbpt_kick.c) is the only EL2 write to a passed port's PHY, and it writes exactly the USB2 PHY sequence:
#  1. el2_usbpt_kick.c (comments stripped) has exactly one store, `write32(` inside kick_wr, and no other store helper, no PMGR, DART, port controller, AIC, wait or
#     allocation symbol; kick_wr is used only as the writer of usb_phy2_sequence.
#  2. usb_phy2.c is pure (no read32/write32/mrs/msr/printf) and issues six writes whose offsets are the four USB2PHY_OFF_* names; usb_phy2.h pins the values.
#  3. usb_phy2_sequence has two callers only: usb.c (the pre-boot bring-up) and el2_usbpt_kick.c.
#  4. drd0 (the debug link) is never armed: el2_usbpt_kick_arm refuses drd 0 and its only caller is el2_usbpt_install; the note and the poll skip port 0.
#  5. The decision is the pure usbpt_phykick_due; the note path does not write PORTSC (no write32 outside kick_wr, checked in 1) and the flag defaults on under USBPT=1.
#  6. The shim names its reason and exit path.
#  7. Self-test: a planted second store, a planted PMGR call and a planted drd0 arm must each fail.
# Usage: check_usbpt_phykick.sh
set -uo pipefail
here=$(cd "$(dirname "$0")" && pwd)
root=$here/../..
# shellcheck source=lib_obsrc.sh
. "$here/lib_obsrc.sh"
src=$root/openboot/src
fail=0
bad() { echo "check_usbpt_phykick: $1" >&2; fail=1; }
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

strip() {
    awk '{ l = $0; out = ""
        while (length(l)) {
            if (inc) { i = index(l, "*/"); if (!i) { l = ""; break } l = substr(l, i + 2); inc = 0; continue }
            a = index(l, "/*"); b = index(l, "//")
            if (b && (!a || b < a)) { out = out substr(l, 1, b - 1); l = ""; break }
            if (a) { out = out substr(l, 1, a - 1); l = substr(l, a + 2); inc = 1; continue }
            out = out l; l = ""
        }
        print out }' "$1"
}

# kick_src FILE: the checks of 1 and 4 on one copy of el2_usbpt_kick.c; prints the failures, returns 1 on any
kick_src() {
    local s st n r=0 w
    s=$(strip "$1")
    n=$(grep -cE '\b(write(8|16|32|64)|set32|clear32|mask32|writeread32|write32_lo|memcpy|memset)[[:space:]]*\(' <<<"$s")
    [ "$n" = 1 ] || { echo "check_usbpt_phykick: $n store sites in $(basename "$1"), expected 1" >&2; r=1; }
    w=$(awk '/^static void kick_wr\(/,/^}/' <<<"$s")
    grep -qE '\bwrite32[[:space:]]*\(' <<<"$w" || { echo "check_usbpt_phykick: the store is not inside kick_wr" >&2; r=1; }
    grep -qE 'write32[[:space:]]*\(\(u64\)\(uintptr_t\)ctx \+ off, val\)' <<<"$w" || { echo "check_usbpt_phykick: kick_wr does not store to ctx + off" >&2; r=1; }
    grep -nE '\b(pmgr[a-z_0-9]*|dart_[a-z_0-9]*|usb_phy_bringup|tps6598x[a-z_0-9]*|hpm[a-z_0-9]*|aic_[a-z_0-9]*|udelay|wfi|wfe|malloc|memalign|heapblock_alloc|spin_lock)\b' <<<"$s" | grep -v 'usbpt_dart' | grep . >&2 && r=1
    [ "$(grep -cE '\bkick_wr\b' <<<"$s")" = 2 ] || { echo "check_usbpt_phykick: kick_wr is not used exactly as the usb_phy2_sequence writer (definition and one use)" >&2; r=1; }
    grep -qE 'usb_phy2_sequence[[:space:]]*\(kick_wr,' <<<"$s" || { echo "check_usbpt_phykick: kick_wr is not passed to usb_phy2_sequence" >&2; r=1; }
    st=$(awk '/^int el2_usbpt_kick_arm\(/,/^}/' <<<"$s")
    grep -qE 'if \(drd == 0 \|\| drd >= USBPT_MAX_PORTS\)' <<<"$st" || { echo "check_usbpt_phykick: el2_usbpt_kick_arm does not refuse drd0" >&2; r=1; }
    awk '/^void el2_usbpt_kick_poll\(/,/^}/' <<<"$s" | grep -qE 'for \(u32 i = 1;' || { echo "check_usbpt_phykick: the poll loop does not start at port 1" >&2; r=1; }
    po=$(awk '/^void el2_usbpt_kick_poll\(/,/^}/' <<<"$s")
    grep -qE 'usb_phy2_sequence[[:space:]]*\(kick_wr, \(void \*\)\(uintptr_t\)k->atc\)' <<<"$po" || { echo "check_usbpt_phykick: the poll does not write the PHY of its own port's k->atc" >&2; r=1; }
    grep -qE 'struct kick_port \*k = &g_kp\[i\]' <<<"$po" || { echo "check_usbpt_phykick: the poll does not take k from g_kp[i]" >&2; r=1; }
    grep -qE 'read32\(k->psc1\)' <<<"$po" && grep -qE 'usbpt_phykick_due\(s1, c1, s2, c2\)' <<<"$po" || { echo "check_usbpt_phykick: the poll does not re-decide on a fresh read before the sequence" >&2; r=1; }
    awk '/__atomic_fetch_and\(&g_pend/{c=NR} /read32\(k->psc1\)/{r=NR} END{exit !(c && r && c < r)}' <<<"$po" || { echo "check_usbpt_phykick: the poll does not clear its pending bit before the PORTSC read" >&2; r=1; }
    grep -qE 'usbpt_phykick_run_at\(k->due_at, k->last_kick' <<<"$po" || { echo "check_usbpt_phykick: the poll does not defer through usbpt_phykick_run_at" >&2; r=1; }
    [ "$(grep -cE '\*[[:space:]]*\(volatile' <<<"$s")" = 0 ] || { echo "check_usbpt_phykick: a raw volatile access in el2_usbpt_kick.c" >&2; r=1; }
    return $r
}

[ -f "$src/el2_usbpt_kick.c" ] || { echo "check_usbpt_phykick: el2_usbpt_kick.c missing" >&2; exit 1; }
kick_src "$src/el2_usbpt_kick.c" || fail=1

# 2
p=$(strip "$src/usb_phy2.c")
grep -nE '\b(read32|write32|mrs|msr|printf)\b' <<<"$p" && bad "usb_phy2.c reaches hardware or prints"
[ "$(grep -cE '^[[:space:]]*wr\(ctx, ' <<<"$p")" = 6 ] || bad "usb_phy2.c does not issue exactly six writes"
grep -E '^[[:space:]]*wr\(ctx, ' <<<"$p" | grep -vE 'wr\(ctx, USB2PHY_OFF_(SIG|CTL|MISCTUNE|USBCTL), USB2PHY_SEQ_[A-Z_0-9]+\);' | grep . && bad "usb_phy2.c writes an offset or value outside the named set"
h=$(strip "$src/usb_phy2.h")
for d in 'USB2PHY_OFF_USBCTL 0x00' 'USB2PHY_OFF_CTL 0x04' 'USB2PHY_OFF_SIG 0x08' 'USB2PHY_OFF_MISCTUNE 0x1c' 'USB2PHY_SEQ_SIG 0x01c1000fu' 'USB2PHY_SEQ_MISCTUNE 0x008c0813u' \
         'USB2PHY_SEQ_CTL_RESET 3u' 'USB2PHY_SEQ_CTL_PORT 2u' 'USB2PHY_SEQ_CTL_RUN 0u' 'USB2PHY_SEQ_USBCTL_RUN 2u'; do
    grep -qE "#define $d\b" <<<"$h" || bad "usb_phy2.h does not pin $d"
done

# 3
# the sources of the two scanned levels (src and src/dbg, each with its soc/<soc>/ directories), as paths relative to src
mapfile -t rels < <(cd "$src" && { ob_files . '*.c'; ob_files dbg '*.c'; } | sed 's,^\./,,')
ob_scan_count check_usbpt_phykick src-c "${#rels[@]}"
callers=$(cd "$src" && grep -lE '\busb_phy2_sequence[[:space:]]*\(' "${rels[@]}" 2>/dev/null | grep -v '^usb_phy2\.c$' | tr '\n' ' ')
[ "$callers" = "el2_usbpt_kick.c usb.c " ] || bad "usb_phy2_sequence callers are '$callers', expected el2_usbpt_kick.c and usb.c"

# 4, 5
arm=$(cd "$src" && grep -lE '\bel2_usbpt_kick_arm[[:space:]]*\(' "${rels[@]}" | grep -v '^el2_usbpt_kick\.c$' | tr '\n' ' ')
[ "$arm" = "el2_usbpt.c " ] || bad "el2_usbpt_kick_arm is called from '$arm', expected el2_usbpt.c only"
awk '/^int el2_usbpt_install/,/^}/' "$src/el2_usbpt.c" | grep -q 'el2_usbpt_kick_arm(drd, xhci)' || bad "el2_usbpt_kick_arm is not called from el2_usbpt_install with the port's own xhci base"
note=$(awk '/^void el2_usbpt_kick_note\(/,/^}/' <<<"$(strip "$src/el2_usbpt_kick.c")")
grep -q 'usbpt_phykick_due(' <<<"$note" || bad "the note path does not use the pure decision"
grep -qE 'USBPT_PHY_KICK \?= 1' "$root/openboot/Makefile" || bad "the Makefile does not default USBPT_PHY_KICK to 1"
grep -q 'USBPT_PHY_KICK=0' "$root/openboot/Makefile" || bad "the Makefile has no USBPT_PHY_KICK=0 branch"

# 6
grep -q 'Reason:    Windows has no model for the ATC USB2 PHY until obusbc' "$src/el2_usbpt_kick.c" || bad "the shim does not name its reason"
grep -q 'Exit path: obusbc owns the PHY; then remove' "$src/el2_usbpt_kick.c" || bad "the shim does not name its exit path"

# 7
d=$tmp/st; mkdir -p "$d"
sed 's/^void el2_usbpt_kick_poll(void)/static void extra(void) { write32(0x1000, 1); }\nvoid el2_usbpt_kick_poll(void)/' "$src/el2_usbpt_kick.c" >"$d/w.c"
sed 's/^void el2_usbpt_kick_poll(void)/static void extra(void) { pmgr_adt_power_enable("x"); }\nvoid el2_usbpt_kick_poll(void)/' "$src/el2_usbpt_kick.c" >"$d/p.c"
sed 's/if (drd == 0 || drd >= USBPT_MAX_PORTS)/if (drd >= USBPT_MAX_PORTS)/' "$src/el2_usbpt_kick.c" >"$d/d.c"
for m in w p d; do
    cmp -s "$d/$m.c" "$src/el2_usbpt_kick.c" && { bad "self-test: mutation $m did not apply"; continue; }
    kick_src "$d/$m.c" >/dev/null 2>&1 && bad "self-test: planted mutation $m was accepted"
done
sed 's/usbpt_phykick_due(s1, c1, s2, c2)/1/' "$src/el2_usbpt_kick.c" >"$d/r.c"
sed 's/usb_phy2_sequence(kick_wr, (void \*)(uintptr_t)k->atc)/usb_phy2_sequence(kick_wr, (void *)(uintptr_t)g_kp[1].atc)/' "$src/el2_usbpt_kick.c" >"$d/b.c"
sed 's/usbpt_phykick_run_at(k->due_at, k->last_kick/usbpt_phykick_run_at(k->due_at, 0/' "$src/el2_usbpt_kick.c" >"$d/g.c"
awk '/__atomic_fetch_and\(&g_pend/{next} /c2 = read32\(k->psc2\);/{print; print "        __atomic_fetch_and(&g_pend, ~(u32)BIT(i), __ATOMIC_ACQ_REL);"; next} {print}' "$src/el2_usbpt_kick.c" >"$d/o.c"
for m in r b g o; do
    cmp -s "$d/$m.c" "$src/el2_usbpt_kick.c" && { bad "self-test: mutation $m did not apply"; continue; }
    kick_src "$d/$m.c" >/dev/null 2>&1 && bad "self-test: planted mutation $m was accepted"
done
kick_src "$src/el2_usbpt_kick.c" >/dev/null 2>&1 || bad "self-test: the control was refused"

[ "$fail" = 0 ] || { echo "check_usbpt_phykick: FAIL" >&2; exit 1; }
echo "check_usbpt_phykick: PASS"
