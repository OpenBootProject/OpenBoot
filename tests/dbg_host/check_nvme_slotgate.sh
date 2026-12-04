#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# The install slot is the only authority over the disk window (installer plan 2.5). Nothing about a disk is compiled in; five facts keep it so:
#   (a) the only writer of the window state is derive's return: derive_window / derive_window_live_apple are called from obslot_boot.c alone, obslot_window_decide
#       (the one function that turns a derive result into a window) from obslot_boot_hw.c alone, obslot_boot_hw_window from the two window preparers alone, and the
#       info page's window fields and the write latch are set only from what those return;
#   (b) med_guard_write and med_gpt_commit_next are reachable only through the mediator's checked path (nvme_med_io.c), and nothing else writes the disk window's guard;
#   (c) ANSN_F_WRITE_ENABLED is set in one function, inside the branch that ran only after obslot_boot_hw_window returned 0 (derive returned 0);
#   (d) the release ELF's .rodata (the whole file, in fact) holds none of the fixture GUIDs in on-disk byte order (nor in text order) and has no NVME_WINDOW_ symbol;
#   (e) the published object's slot region is all zero: obpack never writes it (only fill-slot does, at install time), and a given object is checked too.
# Usage: check_nvme_slotgate.sh [--elf <release ELF>] [--object <packed object>] [<src dir>]
#   (d) needs an ELF: --elf, or OB_SLOTGATE_BUILD=1 builds one from a scratch copy (needs the build venv: OB_BUILD_VENV=<dir>); without either it says SKIPPED.
set -u
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../.." && pwd)
elf=; obj=; src=$root/openboot/src
while [ $# -gt 0 ]; do
    case $1 in
    --elf) elf=$2; shift 2 ;;
    --object) obj=$2; shift 2 ;;
    *) src=$1; shift ;;
    esac
done
fail=0
bad() { echo "check_nvme_slotgate: FAIL: $*"; fail=1; }

# the code lines of the firmware sources that mention a name (comment-only lines left out), as file:line:text
calls() { # name
    grep -rnw --include='*.c' --include='*.h' "$1" "$src" 2>/dev/null | grep -v -E '^[^:]*:[0-9]+:[[:space:]]*(/\*|\*|//)' | sed "s|^$src/||"
}
only_in() { # label name allowed-file-regex  (every code line naming it, other than a definition, is in these files)
    local out
    out=$(calls "$2" | grep -v -E "^$3:" | grep -v -E '^[^:]*\.h:')
    [ -z "$out" ] || bad "$1: $2 appears outside $3: $(echo "$out" | head -3 | tr '\n' ' ')"
}
count_in() { # label name file expected
    local n
    n=$(calls "$2" | grep -c -E "^$3:")
    [ "$n" = "$4" ] || bad "$1: $2 appears $n times in $3, expected $4"
}
body() { # file function: the lines of the function definition
    awk -v n="$2" '$0 ~ "^[a-z].*[ *]" n "\\(" {on=1} on {print} on && /^}/ {exit}' "$1"
}

# (a) ---------------------------------------------------------------------------------------------------------------------------------------------------
# ob_menu.c asks derive for the accept page's offer only (it keeps no window: its w/w2 are locals that are dropped, and it can reach neither the latch nor the info page, see below)
only_in "(a)" derive_window 'obslot_boot\.c|nvme_derive\.c|ob_menu\.c'
only_in "(a)" derive_window_live_apple 'obslot_boot\.c|nvme_derive\.c|ob_menu\.c'
only_in "(a)" obslot_window_decide 'obslot_boot\.c|obslot_boot_hw\.c'
count_in "(a)" obslot_window_decide obslot_boot_hw.c 1
only_in "(a)" obslot_boot_hw_window 'obslot_boot_hw\.c|el2_nvme_med\.c|el2_ans_native\.c'
only_in "(a)" nvme_wlatch_set 'obslot_boot\.c|nvme_wlatch\.c'
only_in "(a)" obslot_boot_latch 'obslot_boot\.c|obslot_boot_hw\.c'
only_in "(a)" nvme_med_set_window 'nvme_med\.c|el2_nvme_med\.c'
# the state of the window in the hardware layer: written from the decision only
n=$(grep -c -E 'g_win_open[[:space:]]*=[^=]' "$src/obslot_boot_hw.c")
[ "$n" = 1 ] || bad "(a) g_win_open is assigned $n times in obslot_boot_hw.c (reset excluded: one assignment from the decision), expected 1"
grep -q -E 'open[[:space:]]*=[[:space:]]*obslot_window_decide\(' "$src/obslot_boot_hw.c" || bad "(a) obslot_boot_hw_window's 'open' is not the return of obslot_window_decide"
# the info page of the native path takes its window from the decision's out-parameters, after a zero return
nb=$(body "$src/el2_ans_native.c" el2_ans_native_prepare)
echo "$nb" | grep -q -E 'wrc[[:space:]]*=[[:space:]]*obslot_boot_hw_window\(' || bad "(a) el2_ans_native_prepare does not take its window from obslot_boot_hw_window"
[ "$(echo "$nb" | grep -c -E '\bi\.win_first[[:space:]]*=')" = 1 ] && [ "$(echo "$nb" | grep -c -E '\bi\.win_last[[:space:]]*=')" = 1 ] || bad "(a) the native info page's window fields are not set exactly once"
echo "$nb" | grep -B2 -E '\bi\.win_first[[:space:]]*=' | grep -q 'if (wrc == 0)' || bad "(a) the native info page's window is not set under 'if (wrc == 0)'"
# the mediator's window: set_window is called from the preparer under 'wrc == 0' (valid) or with false (refused), never from a constant
mb=$(body "$src/el2_nvme_med.c" el2_nvme_med_prepare)
echo "$mb" | grep -q -E 'wrc[[:space:]]*=[[:space:]]*obslot_boot_hw_window\(' || bad "(a) el2_nvme_med_prepare does not take its window from obslot_boot_hw_window"
echo "$mb" | grep -E 'nvme_med_set_window\(' | grep -v -E 'nvme_med_set_window\(&g_med, (true, w\.first, w\.last|false, 0, 0)\)' && bad "(a) nvme_med_set_window is called with something other than the decision's window or false"
# the window fields of the info page itself: only nvme_med_set_window (and the whole-disk window of a rehearsal build) assign them
w=$(grep -n -E 'info\.win_(first|last)[[:space:]]*=' "$src/nvme_med.c" | sed 's/:.*//')
nset=$(body "$src/nvme_med.c" nvme_med_set_window | grep -c -E 'info\.win_(first|last)[[:space:]]*=')
nall=$(echo "$w" | grep -c .)
nrehe=$(awk '/^#ifdef NVME_REHEARSAL/ {on=1} on && /info\.win_(first|last)[[:space:]]*=/ {c++} /^#endif/ {on=0} END {print c+0}' "$src/nvme_med.c")
[ "$nall" = $((nset + nrehe)) ] || bad "(a) nvme_med.c assigns the info page's window outside nvme_med_set_window and the rehearsal block ($nall assignments, $nset + $nrehe expected)"
grep -rn -E 'info\.win_(first|last)[[:space:]]*=' "$src" --include='*.c' | grep -v "nvme_med\.c:" | grep -q . && bad "(a) a file other than nvme_med.c assigns the info page's window"
# no compiled constant of the disk: the header is gone and nothing names it
[ ! -e "$src/nvme_window_cfg.h" ] || bad "(a) nvme_window_cfg.h is back"
grep -rn -E 'NVME_WINDOW_(FIRST|LAST|DISK_GUID|ESP_GUID|APPLE_DIGEST|CFG_SET)|nvme_window_cfg' "$root/openboot" "$root/uefi/OpenBootPkg" "$root/tools" 2>/dev/null | grep -q . && bad "(a) a compiled window constant is referenced again"

# (b) ---------------------------------------------------------------------------------------------------------------------------------------------------
only_in "(b)" med_guard_write 'nvme_med_io\.c|nvme_med_guard\.c'
only_in "(b)" med_gpt_commit_next 'nvme_med_io\.c|nvme_med_gpt\.c'
count_in "(b)" med_guard_write nvme_med_io.c 1
count_in "(b)" med_gpt_commit_next nvme_med_io.c 1
# the guard's one call is in the write branch of the command handler, compiled in write builds only, and a refusal returns before anything is submitted
g=$(grep -n 'med_guard_write(' "$src/nvme_med_io.c" | head -1 | cut -d: -f1)
[ -n "$g" ] && sed -n "$((g - 8)),$((g + 6))p" "$src/nvme_med_io.c" | grep -q 'MED_WRITE_BUILD\|IO_WRITE' || bad "(b) med_guard_write is not in the write branch"
[ -n "$g" ] && sed -n "$g,$((g + 5))p" "$src/nvme_med_io.c" | grep -q 'return ST_LBA_RANGE' || bad "(b) a refused write does not return ST_LBA_RANGE right after the guard"
# the GPT commit machine is stepped only from the one checked path (med_gpt_next is called from the forward state machine inside nvme_med_io.c alone)
only_in "(b)" med_gpt_next 'nvme_med_io\.c'

# (c) ---------------------------------------------------------------------------------------------------------------------------------------------------
sets=$(grep -rn --include='*.c' -E '\|=[[:space:]]*ANSN_F_WRITE_ENABLED' "$src" | sed "s|^$src/||")
[ "$(echo "$sets" | grep -c .)" = 1 ] && echo "$sets" | grep -q '^el2_ans_native\.c:' || bad "(c) ANSN_F_WRITE_ENABLED is not set exactly once, in el2_ans_native.c: $sets"
ln=$(grep -n -E '\|=[[:space:]]*ANSN_F_WRITE_ENABLED' "$src/el2_ans_native.c" | head -1 | cut -d: -f1)
if [ -n "$ln" ]; then
    sed -n "$((ln - 6)),$((ln))p" "$src/el2_ans_native.c" | grep -q 'if (wrc == 0)' || bad "(c) the write flag is not set under 'if (wrc == 0)'"
    sed -n "$((ln - 2)),$((ln))p" "$src/el2_ans_native.c" | grep -q '#ifndef NVME_NO_WRITE' || bad "(c) the write flag is not under '#ifndef NVME_NO_WRITE'"
    fn=$(awk -v l="$ln" 'NR<=l && /^[a-z].*\(/ {f=$0} END {print f}' "$src/el2_ans_native.c")
    echo "$fn" | grep -q 'el2_ans_native_prepare' || bad "(c) the write flag is set outside el2_ans_native_prepare: $fn"
fi
echo "$nb" | grep -n -E 'wrc[[:space:]]*=' | grep -v 'obslot_boot_hw_window(' | grep -v -E 'wrc == 0|wrc != 0' && bad "(c) wrc is assigned from something other than obslot_boot_hw_window"

# (d) ---------------------------------------------------------------------------------------------------------------------------------------------------
guids=$(python3 -I - "$root" <<'PYEOF'
import sys, uuid
sys.path.insert(0, sys.argv[1] + "/tests/fixtures")
sys.path.insert(0, sys.argv[1] + "/tools/slot")
import mk_owner_slot as M
for name in ("DISK_GUID", "ESP_GUID", "WIN_GUID", "MSR_GUID", "WINRE_GUID", "LOG_GUID", "VGID"):
    u = uuid.UUID(getattr(M, name))
    print(name, u.bytes_le.hex(), u.bytes.hex(), str(u))
PYEOF
)
[ -n "$guids" ] || bad "(d) cannot read the fixture GUIDs (tests/fixtures/mk_owner_slot.py)"
tmp=$(mktemp -d) || exit 1
trap 'rm -rf "$tmp"' EXIT
if [ -z "$elf" ] && [ -n "${OB_SLOTGATE_BUILD:-}" ]; then
    # a scratch copy of the tree: the build directory of the working tree (which the other tests read) is not touched
    mkdir -p "$tmp/t" && (cd "$root" && git ls-files -z --cached --others --exclude-standard | tar --null -T - -cf - 2>/dev/null) | tar -x -C "$tmp/t" 2>/dev/null
    [ -d "$tmp/t/openboot" ] || bad "(d) cannot copy the tree"
    rm -rf "$tmp/t/openboot/build"
    [ -z "${OB_BUILD_VENV:-}" ] || PATH=$OB_BUILD_VENV/bin:$PATH
    if make -C "$tmp/t/openboot" -j"$(nproc)" USE_CLANG=1 MTFW_NONE=1 RELEASE=1 NVME_MED=1 NVME_NO_WRITE=0 NVME_WRITE_GATE=slotgate NVME_WLATCH=1 build/openboot-raw.elf > "$tmp/build.log" 2>&1; then
        elf=$tmp/t/openboot/build/openboot-raw.elf
    else
        tail -5 "$tmp/build.log"
        bad "(d) the release build failed (OB_BUILD_VENV=<dir> with cairosvg, pillow and fonttools?)"
    fi
fi
if [ -n "$elf" ]; then
    [ -f "$elf" ] || bad "(d) $elf is not a file"
    if [ -f "$elf" ]; then
        while read -r name le be txt; do
            [ -n "$name" ] || continue
            python3 -I - "$elf" "$le" "$be" "$txt" "$name" <<'PYEOF' || fail=1
import sys
d = open(sys.argv[1], "rb").read()
for what, pat, hay in (("on-disk byte order", bytes.fromhex(sys.argv[2]), d), ("big-endian byte order", bytes.fromhex(sys.argv[3]), d), ("text", sys.argv[4].encode(), d.lower())):
    if pat in hay:
        print("check_nvme_slotgate: FAIL: (d) the ELF holds the fixture %s GUID in %s" % (sys.argv[5], what))
        sys.exit(1)
PYEOF
        done <<<"$guids"
        if command -v nm >/dev/null 2>&1; then
            nm "$elf" 2>/dev/null | grep -q 'NVME_WINDOW_' && bad "(d) the ELF has an NVME_WINDOW_ symbol"
        fi
        strings -a "$elf" 2>/dev/null | grep -q 'NVME_WINDOW_' && bad "(d) the ELF holds an NVME_WINDOW_ string"
        # the section is named in the claim: a release ELF has one
        if command -v objdump >/dev/null 2>&1 || command -v llvm-objdump >/dev/null 2>&1; then
            ( llvm-objdump -h "$elf" 2>/dev/null || objdump -h "$elf" 2>/dev/null ) | grep -q '\.rodata' || echo "check_nvme_slotgate: note: the ELF has no .rodata section (the whole file was searched)"
        fi
    fi
else
    echo "check_nvme_slotgate: (d) SKIPPED: no ELF (--elf <release ELF>, or OB_SLOTGATE_BUILD=1 with OB_BUILD_VENV)"
fi

# (e) ---------------------------------------------------------------------------------------------------------------------------------------------------
# what obpack packs has an empty slot (it has no way to write one but fill-slot), and a given object's slot region is zero
head -c $((0x2000000)) /dev/zero > "$tmp/openboot.bin"
if python3 -I "$root/tools/obpack.py" pack --bin "$tmp/openboot.bin" --payload-tag slotgate -o "$tmp/full.bin" > "$tmp/pack.out" 2>&1; then
    python3 -I "$root/tools/obpack.py" slot-digest "$tmp/full.bin" 2>&1 | grep -q -i 'empty' || bad "(e) a packed object's slot is not empty: $(python3 -I "$root/tools/obpack.py" slot-digest "$tmp/full.bin" 2>&1 | head -2 | tr '\n' ' ')"
else
    bad "(e) obpack pack failed: $(tail -2 "$tmp/pack.out" | tr '\n' ' ')"
fi
grep -n -E 'fill-slot|fill_slot' "$root/tools/obpack.py" | grep -q . || bad "(e) obpack has no fill-slot (the one writer of the slot)"
n=$(grep -c -E 'SLOT_OFF[^=]*\]?[[:space:]]*=[^=]|\[SLOT_OFF:' "$root/tools/obpack.py")
if [ -n "$obj" ]; then
    [ -f "$obj" ] || bad "(e) $obj is not a file"
    if [ -f "$obj" ]; then
        python3 -I "$root/tools/obpack.py" slot-digest "$obj" 2>&1 | grep -q -i 'empty' || bad "(e) the object's install slot region is not all zero: $(python3 -I "$root/tools/obpack.py" slot-digest "$obj" 2>&1 | head -2 | tr '\n' ' ')"
    fi
else
    echo "check_nvme_slotgate: (e) the packer's output was checked; no --object given, nothing published was inspected"
fi
: "$n"

[ $fail = 0 ] && echo "check_nvme_slotgate: PASS"
exit $fail
