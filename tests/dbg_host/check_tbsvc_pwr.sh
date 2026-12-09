#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# TB_SVC_PWR (src/tbsvc/tbsvc_pwr.h, the EL2 TB power service) leaves the default image alone and keeps its build refusals:
#  1. The Makefile refuses TB_SVC_PWR=1 with RELEASE=1, with TB_MON_WRITE=1 and with USBPT_PHY_KICK=1 (USBPT=1, where the kick exists and
#     defaults on) and accepts USBPT=1 USBPT_PHY_KICK=0 (make -n; no build).
#  2. Every hook of the switch in the shared files is inside `#ifdef TB_SVC_PWR` (el2_guest.c, psci_plat.c, uefi_launch.c, dbg_mon.c):
#     no line outside such a block names tbsvc_pwr.
#  3. Default image identity: the default image (USE_CLANG=1 MTFW_NONE=1, no-write) of the series base and of the working tree, both with
#     the same fixed OPENBOOT_VERSION_TAG (version.sh; `git describe --dirty` would always differ), built in scratch worktrees, must have
#     the same sha256, and the working tree's default link must hold no tbsvc_pwr / tb_pwr symbol. The base is TBSVC_PWR_BASE, else the
#     parent of the commit that added src/soc/t6050/tb_ps_word.h (the first commit of the series). If an unrelated change of the default
#     image lands after that base, set TBSVC_PWR_BASE to a later commit that has it. Without clang, the Python packages of the build
#     (cairosvg) or git history this part is a SKIP, reported as such.
# Usage: check_tbsvc_pwr.sh   (TBSVC_PWR_IMAGE=0 skips part 3 on purpose, reported as a skip)
set -uo pipefail
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../.." && pwd)
fail=0
skipped=()
bad() { echo "check_tbsvc_pwr: $1" >&2; fail=1; }

# 1. refusals
mk() { env -u MAKEFLAGS -u MFLAGS -u MAKELEVEL make -s --no-print-directory -n -C "$root/openboot" USE_CLANG=1 MTFW_NONE=1 "$@" build/openboot.bin 2>&1; }
out=$(mk TB_SVC_PWR=1 USBPT_PHY_KICK=0 RELEASE=1)
grep -q 'TB_SVC_PWR=1 is not allowed in a RELEASE image' <<<"$out" || bad "TB_SVC_PWR=1 RELEASE=1 is not refused"
out=$(mk TB_SVC_PWR=1 USBPT_PHY_KICK=0 TB_MON_WRITE=1)
grep -q 'TB_SVC_PWR=1 and TB_MON_WRITE=1 exclude each other' <<<"$out" || bad "TB_SVC_PWR=1 TB_MON_WRITE=1 is not refused"
out=$(mk TB_SVC_PWR=1 USBPT=1) # USBPT_PHY_KICK exists (default 1) only with USBPT=1
grep -q 'TB_SVC_PWR=1 needs USBPT_PHY_KICK=0' <<<"$out" || bad "TB_SVC_PWR=1 USBPT=1 with the default USBPT_PHY_KICK=1 is not refused"
out=$(mk TB_SVC_PWR=1 USBPT=1 USBPT_PHY_KICK=0)
grep -q 'not allowed\|exclude each other\|needs USBPT_PHY_KICK' <<<"$out" && bad "TB_SVC_PWR=1 USBPT_PHY_KICK=0 is refused"

# 2. hooks inside #ifdef TB_SVC_PWR
hooks() { # FILE: prints each line naming tbsvc_pwr outside an #ifdef TB_SVC_PWR block (nesting counted)
    awk '/^[ \t]*#[ \t]*if/ { depth++; st[depth] = ($0 ~ /^[ \t]*#[ \t]*ifdef[ \t]+TB_SVC_PWR([ \t]|$)/) ? 1 : 0; next }
         /^[ \t]*#[ \t]*endif/ { if (depth) depth--; next }
         /^[ \t]*#[ \t]*(else|elif)/ { if (depth) st[depth] = 0; next }
         /tbsvc_pwr/ { ok = 0; for (i = 1; i <= depth; i++) if (st[i]) ok = 1; if (!ok) print FILENAME ":" NR ": " $0 }' "$1"
}
for f in el2_guest.c psci_plat.c uefi_launch.c dbg/dbg_mon.c; do
    o=$(hooks "$root/openboot/src/$f")
    [ -z "$o" ] || { echo "$o" >&2; bad "$f names tbsvc_pwr outside #ifdef TB_SVC_PWR"; }
done
tmp=$(mktemp -d)
cleanup() {
    [ -d "$tmp/base" ] && git -C "$root" worktree remove -f "$tmp/base" >/dev/null 2>&1
    [ -d "$tmp/head" ] && git -C "$root" worktree remove -f "$tmp/head" >/dev/null 2>&1
    rm -rf "$tmp"
}
trap cleanup EXIT
printf 'x();\n#ifdef TB_SVC_PWR\ntbsvc_pwr_el2_init();\n#endif\ntbsvc_pwr_el2_park("x");\n' >"$tmp/plant.c" # self-test: the last line is outside
[ -n "$(hooks "$tmp/plant.c")" ] || bad "self-test: a tbsvc_pwr call outside #ifdef TB_SVC_PWR was not found"

# 3. default image identity
build_default() { # DIR: the default image of the tree at DIR; prints its sha256
    (cd "$1/openboot" && env -u MAKEFLAGS -u MFLAGS -u MAKELEVEL OPENBOOT_VERSION_TAG=tbsvc-pwr-check make -s -j"$(nproc)" USE_CLANG=1 MTFW_NONE=1 \
        build/openboot.bin >"$1.log" 2>&1) || return 1
    sha256sum "$1/openboot/build/openboot.bin" | awk '{print $1}'
}
if [ "${TBSVC_PWR_IMAGE:-1}" = 0 ]; then
    skipped+=("default image identity: TBSVC_PWR_IMAGE=0")
elif ! command -v clang >/dev/null 2>&1 || ! python3 -c 'import cairosvg' >/dev/null 2>&1 || ! git -C "$root" rev-parse HEAD >/dev/null 2>&1; then
    skipped+=("default image identity: no clang, no cairosvg in the first python3, or no git history")
else
    base=${TBSVC_PWR_BASE:-}
    # the reset-hook wait became the default on purpose (default image changed): the series base moves to that commit while it is in the history
    if [ -z "$base" ] && git -C "$root" merge-base --is-ancestor 1279b50 HEAD 2>/dev/null; then
        base=1279b50
    fi
    if [ -z "$base" ]; then
        first=$(git -C "$root" log --diff-filter=A --format=%H -- openboot/src/soc/t6050/tb_ps_word.h | tail -n 1)
        [ -n "$first" ] && base=$(git -C "$root" rev-parse "$first^" 2>/dev/null)
    fi
    if [ -z "$base" ]; then
        skipped+=("default image identity: no series base (tb_ps_word.h is not in the history; set TBSVC_PWR_BASE)")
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
                echo "check_tbsvc_pwr: default image identical to base ${base:0:12}: $sh"
            else
                bad "default image differs from base ${base:0:12}: base $sb, working tree $sh"
            fi
            nm=${LLVM_NM:-llvm-nm}
            if command -v "$nm" >/dev/null 2>&1 && [ -f "$tmp/head/openboot/build/openboot-raw.elf" ]; then
                syms=$("$nm" "$tmp/head/openboot/build/openboot-raw.elf" | grep -E ' (tbsvc_pwr|tbp_|tbe_)' || true)
                [ -z "$syms" ] || bad "the default link holds TB_SVC_PWR symbols: $(head -3 <<<"$syms" | tr '\n' ' ')"
            else
                skipped+=("default link symbols: no llvm-nm or no openboot-raw.elf")
            fi
        fi
    fi
fi

for s in "${skipped[@]}"; do echo "SKIP check_tbsvc_pwr: $s"; done
if [ $fail = 0 ]; then
    echo "check_tbsvc_pwr: PASS (refusals, #ifdef TB_SVC_PWR hooks${skipped:+; part skipped})"
fi
exit $fail
