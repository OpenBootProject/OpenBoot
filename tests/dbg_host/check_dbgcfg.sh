#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# build/dbg_cfg.h carries the debug build switches (DBG_INLINE, DBG_TEST_HANG_MAIN, DBG_DMA_NONCOHERENT, OB_STANDALONE) and nothing else, and flipping
# one never reaches build/build_cfg.h, the prerequisite that decides whether librust.a is rebuilt. The EXIT trap puts
# the default dbg_cfg.h and the original build_cfg.h back, so a failing step leaves neither DBG_INLINE nor a rewritten
# build_cfg.h (a tree built with CHAINLOADING=1 would otherwise want cargo again) behind.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
root=$here/../..
cfg=$root/openboot/build/dbg_cfg.h
bcfg=$root/openboot/build/build_cfg.h
mk() { make -s --no-print-directory -C "$root/openboot" USE_CLANG=1 "$@"; }
fail() { echo "check_dbgcfg: $1" >&2; exit 1; }

# the "librust.a would rebuild" checks compare against a finished build: a tree without openboot/build/librust.a skips them
if [ ! -e "$root/openboot/build/librust.a" ]; then
    echo "SKIP dbgcfg: no firmware build"
    exit 0
fi
[ -e "$bcfg" ] || mk build-cfg
saved=$(mktemp)
cp -p "$bcfg" "$saved"
trap 'cp -p "$saved" "$bcfg"; rm -f "$saved"; mk build/dbg_cfg.h' EXIT

mk build-cfg
before=$(stat -c %y "$bcfg")

# build-cfg is part of the flip run: with DBG_INLINE leaking into CFG it would rewrite build_cfg.h here
mk DBG_INLINE=1 build-cfg build/dbg_cfg.h
grep -q '#define DBG_INLINE' "$cfg" || fail "DBG_INLINE=1 did not reach dbg_cfg.h"
if grep -q DBG_INLINE "$bcfg" || [ "$(stat -c %y "$bcfg")" != "$before" ]; then
    fail "DBG_INLINE=1 reached build_cfg.h, librust.a would rebuild"
fi

# make -n rebuilds nothing; a failing make -n must not read as "no cargo line"
plan=$(make -n -C "$root/openboot" USE_CLANG=1 DBG_INLINE=1 build/openboot.bin) || fail "make -n build/openboot.bin failed"
if grep -q cargo <<<"$plan"; then
    fail "DBG_INLINE=1 would rebuild librust.a"
fi

# the same for the standalone switch
mk OB_STANDALONE=1 NVME_MED=1 build-cfg build/dbg_cfg.h
grep -q '^#define OB_STANDALONE 1$' "$cfg" || fail "OB_STANDALONE=1 did not reach dbg_cfg.h"
if grep -q OB_STANDALONE "$bcfg" || [ "$(stat -c %y "$bcfg")" != "$before" ]; then
    fail "OB_STANDALONE=1 reached build_cfg.h, librust.a would rebuild"
fi
plan=$(make -n -C "$root/openboot" USE_CLANG=1 OB_STANDALONE=1 NVME_MED=1 build/openboot.bin) || fail "make -n build/openboot.bin failed"
if grep -q cargo <<<"$plan"; then
    fail "OB_STANDALONE=1 would rebuild librust.a"
fi

# an unattended boot needs the mediated window: a standalone image without NVME_MED is refused at make time
out=$(make -s -C "$root/openboot" USE_CLANG=1 OB_STANDALONE=1 build/dbg_cfg.h 2>&1) && fail "OB_STANDALONE=1 without NVME_MED=1 was accepted"
grep -q 'OB_STANDALONE=1 needs NVME_MED=1' <<<"$out" || fail "OB_STANDALONE=1 without NVME_MED refusal text missing: $out"

# the failure-policy trigger is a test build: it reaches dbg_cfg.h, is not in the default one, and is refused with an installable write image
mk OB_FAIL_TEST=4 build/dbg_cfg.h
grep -q '^#define OB_FAIL_TEST 4$' "$cfg" || fail "OB_FAIL_TEST=4 did not reach dbg_cfg.h"
out=$(make -s -C "$root/openboot" USE_CLANG=1 OB_STANDALONE=1 NVME_MED=1 OB_PROFILE=release OB_FAIL_TEST=4 build/dbg_cfg.h 2>&1) && fail "OB_FAIL_TEST with OB_STANDALONE=1 OB_PROFILE=release was accepted"
grep -q 'OB_FAIL_TEST is a test build' <<<"$out" || fail "OB_FAIL_TEST write-image refusal text missing: $out"

mk build/dbg_cfg.h
if grep -q DBG_INLINE "$cfg"; then
    fail "the default dbg_cfg.h still has DBG_INLINE"
fi
if grep -q OB_FAIL_TEST "$cfg"; then
    fail "the default dbg_cfg.h still has OB_FAIL_TEST"
fi
grep -q '^#define OB_STANDALONE 0$' "$cfg" || fail "the default dbg_cfg.h lacks #define OB_STANDALONE 0"
# NVME_NO_WRITE is on unless a write build names its gate; the image says so on the console and the log-sync
# monitor command has no write path in it
grep -q '^#define NVME_NO_WRITE 1$' "$cfg" || fail "the default dbg_cfg.h lacks #define NVME_NO_WRITE 1"
out=$(make -s -C "$root/openboot" USE_CLANG=1 NVME_NO_WRITE=0 build/dbg_cfg.h 2>&1) && fail "NVME_NO_WRITE=0 outside the release profile was accepted"
grep -q 'NVME_NO_WRITE=0 without OB_PROFILE=release is retired' <<<"$out" || fail "NVME_NO_WRITE=0 refusal text missing: $out"
out=$(make -s -C "$root/openboot" USE_CLANG=1 NVME_WRITE_GATE=G9 build/dbg_cfg.h 2>&1) && fail "NVME_WRITE_GATE was accepted"
grep -q 'NVME_WRITE_GATE is retired' <<<"$out" || fail "NVME_WRITE_GATE refusal text missing: $out"
mk OB_PROFILE=release build/dbg_cfg.h
grep -q '^#define NVME_WRITE_GATE_ID "release"$' "$cfg" || fail "OB_PROFILE=release did not reach dbg_cfg.h as the write marker"
grep -q '^#define OB_RELEASE_PROFILE 1$' "$cfg" || fail "OB_PROFILE=release did not reach dbg_cfg.h as OB_RELEASE_PROFILE"
grep -q '^#define NVME_WLATCH_ENFORCE 1$' "$cfg" || fail "OB_PROFILE=release did not enforce the write latch"
if grep -q NVME_NO_WRITE "$cfg"; then
    fail "NVME_NO_WRITE=0 left NVME_NO_WRITE in dbg_cfg.h"
fi
mk build/dbg_cfg.h
mk build/openboot.bin
bin=$root/openboot/build/openboot.bin
[ "$(strings "$bin" | grep -c 'nvme: build NO_WRITE=1')" = 1 ] || fail "the default image lacks the NO_WRITE=1 build banner"
[ "$(strings "$bin" | grep -c 'log-sync: write path compiled out')" = 1 ] || fail "the default image lacks the log-sync compiled-out reply"
echo "check_dbgcfg: ok"
