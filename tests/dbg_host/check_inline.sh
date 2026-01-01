#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# The DBG_INLINE bring-up build (DC-2): the debug runtime polled from the main loop, with the guard on the main
# core's own exc_guard. Builds the firmware twice (a flip of build/dbg_cfg.h recompiles every object that includes
# it), so it is run by hand and make test skips it. The EXIT trap puts the default image back if a check fails.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
ob=$here/../../openboot
bin=$ob/build/openboot.bin
log=$(mktemp)
mk() { make -C "$ob" -j"$(nproc)" USE_CLANG=1 "$@" >"$log" 2>&1 || { tail -n 20 "$log" >&2; fail "make $* failed"; }; }
fail() { echo "check_inline: $1" >&2; exit 1; }
trap 'rc=$?; [ -n "${restored-}" ] || make -C "$ob" -j"$(nproc)" USE_CLANG=1 build/openboot.bin >/dev/null 2>&1; rm -f "$log"; exit $rc' EXIT

# the link also proves the guard variables stay defined: dbg_vectors.o reads dbg_guard_armed in every build
mk DBG_INLINE=1 build/openboot.bin

# process substitution: under pipefail a grep -q that exits early would fail the pipe
grep -q 'dbg: inline mode (no lifeline)' < <(strings "$bin") || fail "the inline banner is not in the image"

defined() { llvm-nm --defined-only --format=just-symbols "$ob/build/dbg/$1" || fail "llvm-nm failed on $1"; }
inline_syms=$(defined dbg_inline.o)
for s in dbg_mem_read dbg_mem_write dbg_mmio_read dbg_mmio_write dbg_serror_pending; do
    grep -qx "$s" <<<"$inline_syms" || fail "dbg_inline.o does not define $s"
done

core_syms=$(defined dbg_core.o)
if grep -qx dbg_mem_read <<<"$core_syms"; then
    fail "dbg_core.o still defines dbg_mem_read"
fi
grep -qx dbg_guard_armed <<<"$core_syms" || fail "dbg_core.o does not define dbg_guard_armed"

mk build/openboot.bin
restored=1
if grep -q 'dbg: inline mode' < <(strings "$bin"); then
    fail "the default image carries the inline banner"
fi
echo "check_inline: ok"
