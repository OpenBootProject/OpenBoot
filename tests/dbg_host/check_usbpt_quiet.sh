#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# The AIC-to-vGIC forwarder runs on guest cores in the physical IRQ path: it must not print, allocate, wait or take a lock of its own.
#  1. Reachability: el2_usbpt_fwd.c and el2_vgic.c are compiled once more into scratch objects with the Makefile's own command for the
#     USBPT=1 image (DCP_ZC=1 NVME_MED=1 USBPT=1, which already carries -ffunction-sections); the relocations are walked from
#     .text.el2_usbpt_irq_take, .text.hw_mask_set and .text.hw_mask_clear (the vGIC's mask and EOI hooks, called under the vGIC lock) and must
#     reach no printf|puts|heapblock_alloc|malloc|udelay|wfi|_deep_wfi_helper|spin_lock; from .text.el2_vgic_spi_line_now the same set except
#     spin_lock/spin_unlock (the vGIC lock inside it, the one lock of the path). The usbpt_fold_eoi hook is inlined into el2_vgic_exit and is
#     covered by check_usbpt_vgic_hooks.sh.
#  2. Source: comments stripped, the only AIC write sites in el2_usbpt.c and el2_usbpt_fwd.c are aic_mask_irq/aic_unmask_irq with the table row's
#     vector (row->vector), no other aic write (aic_write, aic_set_sw, write32 of the AIC), no token wfi / _deep_wfi_helper in either file.
#  3. Order: in el2_guest_irq the call of el2_usbpt_irq_take precedes vgic_irq_streak and a return follows it before the streak is touched.
#  4. Self-test: a planted printf, a planted wfi, a planted literal-vector aic_mask_irq (0x5cb), a planted lock in a helper and a planted take after
#     the streak must each fail.
# Without clang or llvm-objdump the walk is a SKIP; the source checks always run. Usage: check_usbpt_quiet.sh (LLVM_OBJDUMP names the tool)
set -uo pipefail
here=$(cd "$(dirname "$0")" && pwd)
root=$here/../..
src=$root/openboot/src
objdump=${LLVM_OBJDUMP:-llvm-objdump}
deny='printf|debug_printf|puts|putchar|heapblock_alloc|malloc|memalign|udelay|wfi|_deep_wfi_helper|spin_lock'
deny_lockok='printf|debug_printf|puts|putchar|heapblock_alloc|malloc|memalign|udelay|wfi|_deep_wfi_helper'
fail=0
skipped=()
nobj=0
nsec=0
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

# strip FILE: the file without /* */ and // comments, one line per input line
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

# aic_sites FILE: 0 when every aic write in FILE is aic_(un)mask_irq(row->vector) and nothing else writes the AIC, and no wfi token
aic_sites() {
    local f=$1 s bad=0
    s=$(strip "$f")
    if grep -E 'aic_(un)?mask_irq[[:space:]]*\(' <<<"$s" | grep -vE 'aic_(un)?mask_irq[[:space:]]*\([[:space:]]*row->vector[[:space:]]*\)' | grep -q .; then
        echo "usbpt_quiet: $(basename "$f"): an AIC mask write with a vector that is not a table row's" >&2; bad=1
    fi
    if grep -qE '\baic_write\b|\baic_set_sw\b|aic->base' <<<"$s"; then
        echo "usbpt_quiet: $(basename "$f"): an AIC write other than MaskSet/MaskClr of a row" >&2; bad=1
    fi
    if grep -qE '\bwfi\b|_deep_wfi_helper' <<<"$s"; then
        echo "usbpt_quiet: $(basename "$f"): a wfi token" >&2; bad=1
    fi
    return $bad
}

# guest_order FILE: el2_guest_irq calls el2_usbpt_irq_take before vgic_irq_streak and returns on its true result before the streak is touched
guest_order() {
    local body t s between
    body=$(strip "$1" | awk '/^void el2_guest_irq/,/^}/')
    t=$(grep -n 'el2_usbpt_irq_take[[:space:]]*(' <<<"$body" | head -n 1 | cut -d: -f1)
    s=$(grep -n 'vgic_irq_streak[[:space:]]*(' <<<"$body" | head -n 1 | cut -d: -f1)
    [ -n "$t" ] && [ -n "$s" ] && [ "$t" -lt "$s" ] || { echo "usbpt_quiet: el2_guest_irq does not call el2_usbpt_irq_take before vgic_irq_streak" >&2; return 1; }
    between=$(sed -n "${t},$((s - 1))p" <<<"$body")
    grep -qE '^[[:space:]]*if[[:space:]]*\([[:space:]]*el2_usbpt_irq_take[[:space:]]*\(\)[[:space:]]*\)' <<<"$between" && grep -qE '\breturn;' <<<"$between" ||
        { echo "usbpt_quiet: a true el2_usbpt_irq_take does not return before the streak" >&2; return 1; }
}

# reach_walk OBJ ROOT...: the external symbols reachable from the roots through relocations, then a line "#N" (sections visited); 2 on a missing root
reach_walk() {
    local o=$1 t r
    shift
    t=$("$objdump" -t "$o") || return 1
    r=$("$objdump" -r "$o") || return 1
    { sed 's/^/S /' <<<"$t"; sed 's/^/R /' <<<"$r"; } | awk -v roots="$*" '
        $1 == "S" && NF >= 4 { k = NF - 2; if ($(NF - 1) ~ /^\.(hidden|protected|internal)$/) k = NF - 3; sec[$NF] = $k; defd[$k] = 1 }
        $1 == "R" && $2 == "RELOCATION" { cur = $5; gsub(/[\[\]:]/, "", cur); known[cur] = 1; next }
        $1 == "R" && NF == 4 && $2 ~ /^[0-9a-f]+$/ { v = $4; sub(/[+-]0x[0-9a-f]+$/, "", v); rel[cur, ++nrel[cur]] = v }
        END {
            nr = split(roots, rr, " ")
            for (i = 1; i <= nr; i++) {
                if (!(rr[i] in known) && !(rr[i] in defd)) exit 2
                if (!(rr[i] in seen)) { seen[rr[i]] = 1; queue[++qn] = rr[i] }
            }
            for (qi = 1; qi <= qn; qi++) {
                s = queue[qi]
                for (i = 1; i <= nrel[s]; i++) {
                    v = rel[s, i]; tgt = ""
                    if (substr(v, 1, 1) == ".") tgt = v
                    else if ((v in sec) && sec[v] != "*UND*") tgt = sec[v]
                    else ext[v] = 1
                    if (tgt != "" && !(tgt in seen)) { seen[tgt] = 1; queue[++qn] = tgt }
                }
            }
            for (e in ext) print e
            print "#" qn
        }' | sort
    return "${PIPESTATUS[1]}"
}

# reach_check OBJ DENY ROOT...: 0 when the roots reach no symbol matching DENY (counts the sections walked); prints the reached set to $tmp/reached
reach_check() {
    local o=$1 d=$2 out s bad=0
    shift 2
    out=$(reach_walk "$o" "$@") || { echo "usbpt_quiet: cannot walk the relocations of $(basename "$o") from $*" >&2; return 1; }
    nsec=$((nsec + $(grep '^#' <<<"$out" | tr -d '#')))
    out=$(grep -v '^#' <<<"$out")
    for s in $out; do
        grep -qxE "$d" <<<"$s" && { echo "usbpt_quiet: $* reach $s" >&2; bad=1; }
    done
    reached=$(tr '\n' ' ' <<<"$out" | sed 's/ $//; s/ /, /g')
    return $bad
}

# scratch FILE OUT [SRC]: FILE (default of the src/ tree) compiled with the Makefile's own command for the USBPT=1 image into OUT; SRC replaces the source.
# 0 done, 1 failed, 2 not possible.
scratch_extra=()
scratch() {
    local f=$1 out=$2 repl=${3:-} line a args=() skip=0 t
    [ -f "$root/openboot/Makefile" ] || return 2
    line=$(env -u MAKEFLAGS -u MFLAGS -u MAKELEVEL make -s --no-print-directory -n -B -C "$root/openboot" USE_CLANG=1 ARCH=aarch64-linux-gnu DCP_ZC=1 NVME_MED=1 USBPT=1 \
        "build/${f%.c}.o" 2>/dev/null | grep -E "^[^ ]*clang[^ ]* .*src/${f//./\\.}" | head -n 1)
    [ -n "$line" ] || return 1
    eval "a=($line)"
    for t in "${a[@]}"; do
        if [ "$skip" = 1 ]; then skip=0; continue; fi
        case $t in
            -MMD|-MP) ;;
            -MF|-MQ|-o) skip=1 ;;
            src/"$f") args+=("${repl:-$t}") ;;
            *) args+=("$t") ;;
        esac
    done
    (cd "$root/openboot" && "${args[@]}" "${scratch_extra[@]}" -ffunction-sections -o "$out") >/dev/null 2>&1
}

# 1 (source)
for f in el2_usbpt.c el2_usbpt_fwd.c el2_usbpt_kick.c; do
    [ -f "$src/$f" ] || { echo "usbpt_quiet: missing $f" >&2; fail=1; continue; }
    aic_sites "$src/$f" || fail=1
done
guest_order "$src/el2_guest.c" || fail=1

# 2 (walk)
take_roots=(.text.el2_usbpt_irq_take)
vgic_roots=(.text.hw_mask_set .text.hw_mask_clear)
reached=""
if command -v clang >/dev/null 2>&1 && command -v "$objdump" >/dev/null 2>&1; then
    scratch el2_usbpt_fwd.c "$tmp/fwd.o"; rc=$?
    case $rc in
        0) nobj=$((nobj + 1)); reach_check "$tmp/fwd.o" "$deny" "${take_roots[@]}" || fail=1 ;;
        2) skipped+=("relocation walk: no openboot Makefile") ;;
        *) echo "usbpt_quiet: cannot compile el2_usbpt_fwd.c with the Makefile's command" >&2; fail=1 ;;
    esac
    # the IRQ-path half of the PHY kick (el2_usbpt_kick_note, called from el2_usbpt_irq_take) is held to the same rule: reads and an atomic request only
    if [ "$rc" = 0 ]; then
        # el2_usbpt_kick.c is empty without USBPT and USBPT_PHY_KICK=1, which build/dbg_cfg.h carries only after a USBPT=1 build (other scripts rewrite it): named here, the same values
        scratch_extra=(-DUSBPT= -DUSBPT_PHY_KICK=1)
        scratch el2_usbpt_kick.c "$tmp/kick.o"
        kick_rc=$?
        scratch_extra=()
        case $kick_rc in
            0) nobj=$((nobj + 1)); reach_check "$tmp/kick.o" "$deny" .text.el2_usbpt_kick_note || fail=1 ;;
            *) echo "usbpt_quiet: cannot compile el2_usbpt_kick.c with the Makefile's command" >&2; fail=1 ;;
        esac
    fi
    if [ "$rc" = 0 ]; then
        scratch el2_vgic.c "$tmp/vgic.o"
        case $? in
            0) nobj=$((nobj + 1))
               reach_check "$tmp/vgic.o" "$deny" "${vgic_roots[@]}" || fail=1
               reach_check "$tmp/vgic.o" "$deny_lockok" .text.el2_vgic_spi_line_now || fail=1 ;;
            *) echo "usbpt_quiet: cannot compile el2_vgic.c with the Makefile's command" >&2; fail=1 ;;
        esac
    fi
else
    skipped+=("relocation walk: no clang or llvm-objdump")
fi

# 4 (self-test)
selftest() {
    local d=$tmp/st mut
    mkdir -p "$d"
    # planted printf, and a planted spin_lock in a static helper: the walk must refuse; the unmodified file is the control
    if [ "$rc" = 0 ]; then
        sed 's/^    ev = aic_ack();/    ev = aic_ack();\n    printf("x");/' "$src/el2_usbpt_fwd.c" >"$d/p.c"
        sed 's/^bool el2_usbpt_irq_take(void)/static void helper(void) { spin_lock(0); }\nbool el2_usbpt_irq_take(void)/; s/^    ev = aic_ack();/    ev = aic_ack();\n    helper();/' "$src/el2_usbpt_fwd.c" >"$d/l.c"
        grep -q 'printf("x")' "$d/p.c" && grep -q 'helper();' "$d/l.c" || { echo "usbpt_quiet: self-test: a mutation did not apply" >&2; fail=1; return; }
        for m in p l; do
            sed -i '1i #include "utils.h"\nint printf(const char *, ...);' "$d/$m.c"
            if scratch el2_usbpt_fwd.c "$d/$m.o" "$d/$m.c"; then
                reach_check "$d/$m.o" "$deny" "${take_roots[@]}" 2>/dev/null && { echo "usbpt_quiet: self-test: a planted ${m/p/printf}${m/l/lock} was accepted" >&2; fail=1; }
            else
                echo "usbpt_quiet: self-test: the planted $m object did not compile" >&2; fail=1
            fi
        done
    fi
    # planted wfi token and planted literal-vector write
    sed 's/^    ev = aic_ack();/    ev = aic_ack();\n    __asm__ volatile("wfi");/' "$src/el2_usbpt_fwd.c" >"$d/w.c"
    aic_sites "$d/w.c" 2>/dev/null && { echo "usbpt_quiet: self-test: a planted wfi was accepted" >&2; fail=1; }
    sed 's/aic_mask_irq(row->vector)/aic_mask_irq (0x5cb)/' "$src/el2_usbpt_fwd.c" >"$d/v.c"
    cmp -s "$d/v.c" "$src/el2_usbpt_fwd.c" && { echo "usbpt_quiet: self-test: the vector mutation did not apply" >&2; fail=1; }
    aic_sites "$d/v.c" 2>/dev/null && { echo "usbpt_quiet: self-test: a planted literal-vector aic_mask_irq was accepted" >&2; fail=1; }
    # planted take after the streak
    awk '/^void el2_guest_irq/ { g = 1 } g && /el2_usbpt_irq_take/ { skip = 3 } skip > 0 { skip--; next } { print }
         g && /bound = vgic_irq_streak/ { print "    if (el2_usbpt_irq_take())\n        return;" }' "$src/el2_guest.c" >"$d/g.c"
    guest_order "$d/g.c" 2>/dev/null && { echo "usbpt_quiet: self-test: a take after the streak was accepted" >&2; fail=1; }
    # the controls: the real files pass the same source checks (a self-test that rejects everything proves nothing)
    aic_sites "$src/el2_usbpt_fwd.c" 2>/dev/null || { echo "usbpt_quiet: self-test: the control el2_usbpt_fwd.c was refused" >&2; fail=1; }
    guest_order "$src/el2_guest.c" 2>/dev/null || { echo "usbpt_quiet: self-test: the control el2_guest.c was refused" >&2; fail=1; }
}
if command -v clang >/dev/null 2>&1 && command -v "$objdump" >/dev/null 2>&1; then
    selftest
else
    # the source half of the self-test needs no compiler
    rc=1
    selftest
fi

for s in "${skipped[@]}"; do echo "SKIP $s"; done
if [ "$fail" != 0 ]; then
    echo "check_usbpt_quiet: FAIL" >&2
    exit 1
fi
echo "check_usbpt_quiet: PASS ($nobj objects, $nsec sections walked)"
