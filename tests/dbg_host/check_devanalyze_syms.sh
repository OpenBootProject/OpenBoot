#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# Zero MMIO by construction: the analysis objects (devcomp.o, devanalyze.o) may reference only an allow-list of
# undefined symbols. A register accessor, an mrs/msr helper or a guarded read is not on it. Inspects the built objects
# with llvm-nm, in the style of check_boundary.sh, not the source text. A self-test proves an object that calls a
# forbidden symbol is rejected.
set -eu
here=$(cd "$(dirname "$0")" && pwd)
src=$here/../../openboot/src
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
allow=" memcpy memset memcmp devtable_find devtable_find_chip devtable_at devtable_count devtable_tier "
cflags="-std=gnu11 -O2 -Wall -Wextra -Werror -I$src"

check() { # objects...
    local rc=0 o s defined undefined
    defined=" $(llvm-nm --defined-only --format=just-symbols "$@" | tr '\n' ' ') "
    for o in "$@"; do
        undefined=$(llvm-nm --undefined-only --format=just-symbols "$o")
        for s in $undefined; do
            if [[ $defined != *" $s "* && $allow != *" $s "* ]]; then
                echo "devanalyze-syms: $o: $s"
                rc=1
            fi
        done
    done
    return $rc
}

objs=()
for f in devcomp devanalyze; do
    [ -f "$src/$f.c" ] || continue
    clang $cflags -c -o "$tmp/$f.o" "$src/$f.c"
    objs+=("$tmp/$f.o")
done
[ ${#objs[@]} -gt 0 ] || { echo "devanalyze-syms: no analysis sources"; exit 1; }
check "${objs[@]}"

cat > "$tmp/bad.c" <<'C'
extern unsigned guarded_read32(unsigned long);
unsigned bad(void) { return guarded_read32(0x2b0000000ul); }
C
clang $cflags -c -o "$tmp/bad.o" "$tmp/bad.c"
if check "$tmp/bad.o" > "$tmp/bad.out"; then
    echo "devanalyze-syms: self-test: a forbidden symbol was accepted"
    exit 1
fi
grep -q 'guarded_read32' "$tmp/bad.out"
echo "check_devanalyze_syms: ${#objs[@]} analysis objects reference only the allow-list"
