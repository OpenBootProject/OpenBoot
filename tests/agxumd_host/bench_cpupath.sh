#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# CPUBURN.md: bench_cpupath.c built (-O2, no sanitizer) against an OLD tree and this tree; the HASH lines must be equal (byte-identical output), the TIME lines are before / after.
# Usage: bench_cpupath.sh <old tree root> [out dir]   (the old tree: e.g. `git worktree add --detach <dir> <commit>`)
set -eu
here=$(cd "$(dirname "$0")" && pwd)
new=$(cd "$here/../.." && pwd)
old=$(cd "$1" && pwd)
out=${2:-$here/build/bench_cpupath}
mkdir -p "$out"
srcs=$(make -s -C "$here" -f Makefile -f <(printf 'pv:\n\t@echo $(SRC_gen1)\n') pv)
build() {   # <tree> <exe> [defines]
    local t=$1 exe=$2; shift 2
    local list=""
    for s in $srcs; do list="$list $t/tests/agxumd_host/$s"; done
    (cd "$t/tests/agxumd_host" && cc -pthread -std=gnu11 -O2 -w "$@" -I../../win/gpu/agxumd -I../../win/gpu/agxumd/third_party/agx3c -I../../win/gpu/agxumd/gen -I../../win/gpu/agxkmd/core -I. \
        -o "$exe" "$here/bench_cpupath.c" $list -lm)
}
build "$old" "$out/bench_old"
build "$new" "$out/bench_new" -DAGX_BENCH_NEWFILL
"$out/bench_old" > "$out/old.txt"
"$out/bench_new" > "$out/new.txt"
grep '^HASH' "$out/old.txt" > "$out/old.hash"
grep '^HASH' "$out/new.txt" > "$out/new.hash"
if cmp -s "$out/old.hash" "$out/new.hash"; then echo "bench_cpupath: $(wc -l < "$out/new.hash") HASH lines IDENTICAL old vs new"; else echo "bench_cpupath: HASH DIFFERS"; diff "$out/old.hash" "$out/new.hash" | head; exit 1; fi
paste -d'|' <(grep '^TIME' "$out/old.txt") <(grep '^TIME' "$out/new.txt" | sed 's/^TIME //') > "$out/times.txt"
