#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# The virtual xHCI runs on guest vCPUs (the window trap and every vCPU's tick): it must not print, allocate or reach a driver.
#  1. Pure objects: the undefined symbols of vxhci.o vusb_dev.o vkbd.o vinput.o input_ring.o vmsc.o (openboot/build), less the symbols these
#     six objects define among themselves (vxhci calls vusb, vinput calls vkbd and input_ring), are a subset of
#     memcpy|memset|memcmp|dbg_crc32. A missing object fails once any of them exists.
#  2. Reachability: el2_vxhci.c is compiled once more into a scratch object with the Makefile's own command (plus
#     -ffunction-sections); the relocations are walked from .text.el2_vxhci_tick and .text.el2_vxhci_handle_dabort through every section
#     they reference; the external symbols reached must not include a print or an allocator. The reached set is printed. Without clang
#     or llvm-objdump this is a SKIP.
#  3. Self-test: a scratch copy of vkbd.c calling printf is refused by step 1, a scratch object whose tick reaches puts through a static
#     helper by step 2.
# Usage: check_vxhci_quiet.sh   (LLVM_NM and LLVM_OBJDUMP name the tools)
set -uo pipefail
here=$(cd "$(dirname "$0")" && pwd)
root=$here/../..
bld=$root/openboot/build
pure_objs='vxhci vusb_dev vkbd vinput input_ring vmsc'
pure_allow='memcpy|memset|memcmp|dbg_crc32'
reach_deny='printf|puts|putchar|iodev_console_write|lifeline_log_write|heapblock_alloc|malloc|memalign'
nm=${LLVM_NM:-llvm-nm}
objdump=${LLVM_OBJDUMP:-llvm-objdump}
fail=0
skipped=()
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

# check_pure OBJ...: every undefined symbol is defined by one of the objects or is in pure_allow; 1 on any other, on a missing object or a
# failing llvm-nm.
check_pure() {
    local o out s bad=0 defs=""
    for o in "$@"; do
        [ -f "$o" ] && defs+=$("$nm" --defined-only -j "$o" 2>/dev/null)$'\n'
    done
    for o in "$@"; do
        [ -f "$o" ] || { echo "vxhci_quiet: missing object $o" >&2; bad=1; continue; }
        out=$("$nm" --undefined-only -j "$o" 2>/dev/null) || { echo "vxhci_quiet: $nm failed on $o" >&2; bad=1; continue; }
        for s in $out; do
            grep -qxE "$pure_allow" <<<"$s" || grep -qxF "$s" <<<"$defs" || { echo "vxhci_quiet: $(basename "$o") references $s" >&2; bad=1; }
        done
    done
    return $bad
}

# reach_walk OBJ ROOT-SECTION: the external symbols reachable from ROOT-SECTION through relocations, one per line, sorted. A relocation
# names a section (a local function or datum) or a symbol; a symbol defined in the object is followed into its section.
reach_walk() {
    local o=$1 root=$2 t r
    t=$("$objdump" -t "$o") || return 1
    r=$("$objdump" -r "$o") || return 1
    { sed 's/^/S /' <<<"$t"; sed 's/^/R /' <<<"$r"; } | awk -v root="$root" '
        $1 == "S" && NF >= 4 { k = NF - 2; if ($(NF - 1) ~ /^\.(hidden|protected|internal)$/) k = NF - 3; sec[$NF] = $k; defd[$k] = 1 }
        $1 == "R" && $2 == "RELOCATION" { cur = $5; gsub(/[\[\]:]/, "", cur); known[cur] = 1; next }
        $1 == "R" && NF == 4 && $2 ~ /^[0-9a-f]+$/ { v = $4; sub(/[+-]0x[0-9a-f]+$/, "", v); rel[cur, ++nrel[cur]] = v }
        END {
            if (!(root in known) && !(root in defd)) exit 2
            queue[qn = 1] = root; seen[root] = 1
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
        }' | sort
    return "${PIPESTATUS[1]}"
}

# reach_roots OBJ ROOT...: the union of what the roots reach; prints it, returns 1 when a root cannot be walked or a denied symbol is in it.
reach_roots() {
    local o=$1 root out all="" s bad=0
    shift
    for root in "$@"; do
        out=$(reach_walk "$o" "$root") || { echo "vxhci_quiet: cannot walk the relocations of $(basename "$o") from $root" >&2; return 1; }
        all+="$out"$'\n'
    done
    all=$(sort -u <<<"$all" | sed '/^$/d')
    for s in $all; do
        grep -qxE "$reach_deny" <<<"$s" && { echo "vxhci_quiet: tick and trap reach $s" >&2; bad=1; }
    done
    reached=$(tr '\n' ' ' <<<"$all" | sed 's/ $//; s/ /, /g')
    return $bad
}

# glue_scratch DIR: el2_vxhci.c compiled with the Makefile's own command into DIR/glue.o. 0 done, 1 failed, 2 not possible.
glue_scratch() {
    local d=$1 line a args=() skip=0 t
    [ -f "$root/openboot/Makefile" ] || return 2
    line=$(env -u MAKEFLAGS -u MFLAGS -u MAKELEVEL make -s --no-print-directory -n -B -C "$root/openboot" USE_CLANG=1 build/el2_vxhci.o 2>/dev/null |
        grep -E '^[^ ]*clang[^ ]* .*src/el2_vxhci\.c' | head -n 1)
    [ -n "$line" ] || return 1
    eval "a=($line)"
    for t in "${a[@]}"; do
        if [ "$skip" = 1 ]; then skip=0; continue; fi
        case $t in
            -MMD|-MP) ;;
            -MF|-MQ|-o) skip=1 ;;
            *) args+=("$t") ;;
        esac
    done
    (cd "$root/openboot" && "${args[@]}" -ffunction-sections -o "$d/glue.o") >/dev/null 2>&1
}

objs=()
for n in $pure_objs; do objs+=("$bld/$n.o"); done
any=0
for o in "${objs[@]}"; do [ -f "$o" ] && any=1; done
if [ "$any" = 0 ]; then
    # Nothing built: a missing object is a failure (the quiet check is part of the build's tests), never a pass.
    echo "vxhci_quiet: no pure object in $bld (build openboot first)" >&2
    fail=1
else
    check_pure "${objs[@]}" || fail=1
fi

reached=""
glue_reached=""
roots=(.text.el2_vxhci_tick .text.el2_vxhci_handle_dabort)
if command -v clang >/dev/null 2>&1 && command -v "$objdump" >/dev/null 2>&1; then
    glue_scratch "$tmp"
    case $? in
        0) reach_roots "$tmp/glue.o" "${roots[@]}" || fail=1
           glue_reached=$reached ;;
        2) skipped+=("el2_vxhci relocation walk: no openboot Makefile") ;;
        *) echo "vxhci_quiet: cannot compile el2_vxhci.c with the Makefile's command" >&2; fail=1 ;;
    esac
else
    skipped+=("el2_vxhci relocation walk: no clang or llvm-objdump")
fi

# self-test
if command -v clang >/dev/null 2>&1 && command -v "$nm" >/dev/null 2>&1; then
    printf 'int printf(const char *, ...);\nvoid vkbd_selftest(void) { printf("x"); }\n' >"$tmp/vkbd.c"
    if clang --target=aarch64-linux-gnu -ffreestanding -O2 -c -o "$tmp/vkbd.o" "$tmp/vkbd.c" 2>/dev/null; then
        check_pure "$tmp/vkbd.o" 2>/dev/null && { echo "check_vxhci_quiet: self-test: a vkbd.c calling printf was accepted" >&2; fail=1; }
    else
        skipped+=("pure-object self-test: clang cannot build for aarch64")
    fi
    printf 'void puts(const char *);\nvoid other(void) { puts("y"); }\nstatic void helper(void) { puts("x"); }\nvoid el2_vxhci_tick(void) { helper(); }\nvoid el2_vxhci_handle_dabort(void) { }\n' >"$tmp/w.c"
    printf 'void *memcpy(void *, const void *, unsigned long);\nvoid puts(const char *);\nstatic void helper(char *d) { memcpy(d, d, 4); }\nvoid el2_vxhci_tick(char *a) { helper(a); }\nvoid el2_vxhci_handle_dabort(void) { }\nvoid other(void) { puts("y"); }\n' >"$tmp/w_ok.c"
    if command -v "$objdump" >/dev/null 2>&1 &&
       clang --target=aarch64-linux-gnu -ffreestanding -O0 -ffunction-sections -c -o "$tmp/w.o" "$tmp/w.c" 2>/dev/null &&
       clang --target=aarch64-linux-gnu -ffreestanding -O0 -ffunction-sections -c -o "$tmp/w_ok.o" "$tmp/w_ok.c" 2>/dev/null; then
        reach_roots "$tmp/w.o" "${roots[@]}" 2>/dev/null && { echo "check_vxhci_quiet: self-test: puts reached through a static helper was accepted" >&2; fail=1; }
        reach_roots "$tmp/w_ok.o" "${roots[@]}" 2>/dev/null || { echo "check_vxhci_quiet: self-test: a tick reaching only memcpy was refused (puts in an unrelated function is not reached)" >&2; fail=1; }
        reach_roots "$tmp/w_ok.o" .text.no_such_function 2>/dev/null && { echo "check_vxhci_quiet: self-test: a missing root section passed" >&2; fail=1; }
    else
        skipped+=("relocation-walk self-test: clang cannot build for aarch64 or no llvm-objdump")
    fi
else
    skipped+=("self-test: no clang or llvm-nm")
fi

for s in "${skipped[@]}"; do echo "SKIP $s"; done
if [ "$fail" != 0 ]; then
    echo "check_vxhci_quiet: FAIL" >&2
    exit 1
fi
if [ -n "$glue_reached" ]; then
    echo "check_vxhci_quiet: pure objects ok; tick and trap reach $glue_reached"
else
    echo "check_vxhci_quiet: pure objects ok; SKIP the tick and trap walk"
fi
