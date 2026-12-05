#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# RELEASE=1 really removes the debug test-input hypercall and the monitor's `obhid` command (docs/obhid-debug.md sections 6 and 7,
# final-review-4 M1), and the default build keeps both. Objects only, no ELF link, no firmware image: the four units that carry
# `#ifndef RELEASE` gates of this stream (el2_obhid.c, el2_guest_cfg.c, el2_guest.c, dbg/dbg_mon.c) are compiled with the Makefile's
# own command in a scratch copy of the tree, three times:
#   default   no RELEASE            build_cfg.h empty
#   release   RELEASE=1             build_cfg.h holds `#define RELEASE`, which is the only way a real build sets it
#   forced    EXTRA_CFLAGS=-DRELEASE  the reference for what the gates remove (not how a real build is made)
# Checks:
#  1. release: build/build_cfg.h defines RELEASE (the premise), and none of el2_obhid_test_hvc, cmd_obhid or the string 'obhid: start'
#     is present in any of the four objects (llvm-nm for the symbols, the object's bytes for the string); el2_guest.o does not reference
#     el2_obhid_test_hvc (its only caller).
#  2. each release object is byte-identical to its forced object: the gate in the unit saw RELEASE through the generated header, in the
#     unit itself (a unit that does not include the header compiles as the default object and differs from the forced one), and the
#     release object differs from the default object (so the gates remove something in every one of the four units).
#  3. default: el2_obhid_test_hvc is defined in el2_obhid.o, cmd_obhid in dbg_mon.o, the string 'obhid: start' is in dbg_mon.o, and
#     el2_guest.o references el2_obhid_test_hvc.
#  4. self-test: a scratch copy in which one unit does not see the generated header (its include of release_gate.h removed; el2_obhid.c gets it through el2_obhid.h) must fail
#     with that unit named, for each of the four units; a missing llvm-nm and a missing object must fail too. The checks never pass
#     for want of a tool or an object.
# Usage: check_release_gate.sh   (LLVM_NM names the tool; CHECK_RELEASE_GATE_NO_SELFTEST=1 skips step 4; a scratch directory is made
# under ${TMPDIR:-/tmp} and removed)
set -uo pipefail
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../.." && pwd)
nm=${LLVM_NM:-llvm-nm}
units=(el2_obhid el2_guest_cfg el2_guest dbg/dbg_mon)
fail=0
scratch=$(mktemp -d "${TMPDIR:-/tmp}/check_release_gate.XXXXXX") || { echo "check_release_gate: cannot make a scratch directory"; exit 1; }
trap 'rm -rf "$scratch"' EXIT

bad() { echo "check_release_gate: FAIL: $*"; fail=1; }

# copy_tree DEST: the parts of the tree the four units compile against, without any build output
copy_tree() {
    local d=$1
    mkdir -p "$d/uefi/OpenBootPkg" "$d/win/input/obhid"
    ( cd "$root" && tar -c --exclude='openboot/build' --exclude='openboot/rust/target' --exclude='openboot/tests' \
        openboot include devices tools/devgen/devgen.py ) | tar -x -C "$d" || return 1
    cp -R "$root/uefi/OpenBootPkg/Include" "$d/uefi/OpenBootPkg/" || return 1
    cp -R "$root/win/input/obhid/core" "$d/win/input/obhid/" || return 1
}

# build_objs TREE TAG [make args..]: compile the four units; the objects are left in TREE/openboot/build, copied to TREE/obj-TAG
build_objs() {
    local t=$1 tag=$2; shift 2
    rm -rf "$t/openboot/build"
    local objs=() u
    for u in "${units[@]}"; do objs+=("build/$u.o"); done
    ( cd "$t/openboot" && make -s USE_CLANG=1 ARCH=aarch64-linux-gnu "$@" "${objs[@]}" ) >"$t/make-$tag.log" 2>&1 || {
        bad "make of the four objects ($tag) failed, see below"; tail -20 "$t/make-$tag.log"; return 1; }
    mkdir -p "$t/obj-$tag/dbg"
    for u in "${units[@]}"; do
        [ -f "$t/openboot/build/$u.o" ] || { bad "no object build/$u.o ($tag)"; return 1; }
        cp "$t/openboot/build/$u.o" "$t/obj-$tag/$u.o"
    done
    cp "$t/openboot/build/build_cfg.h" "$t/obj-$tag/build_cfg.h"
}

# syms OBJ: the defined and undefined symbol names of OBJ; fails if llvm-nm is missing or cannot read it
syms() { "$nm" "$1" 2>/dev/null | awk '{print $NF}'; return "${PIPESTATUS[0]}"; }

has_sym() { # OBJ SYM
    local out
    out=$(syms "$1") || { bad "llvm-nm failed on $1 (tool missing or object unreadable)"; return 2; }
    grep -qx -- "$2" <<<"$out"
}

# run_checks TREE: steps 1-3 on a tree; prints one FAIL line per violation
run_checks() {
    local t=$1 u o
    build_objs "$t" default || return 1
    build_objs "$t" release RELEASE=1 || return 1
    build_objs "$t" forced EXTRA_CFLAGS=-DRELEASE || return 1
    grep -qx '#define RELEASE' "$t/obj-release/build_cfg.h" || bad "RELEASE=1 did not put '#define RELEASE' into build_cfg.h"
    [ -s "$t/obj-default/build_cfg.h" ] && bad "the default build_cfg.h is not empty"
    # 1. release objects
    local gone=("el2_obhid:el2_obhid_test_hvc" "dbg/dbg_mon:cmd_obhid" "el2_guest:el2_obhid_test_hvc")
    local g
    for g in "${gone[@]}"; do
        u=${g%%:*}
        has_sym "$t/obj-release/$u.o" "${g#*:}"; case $? in 0) bad "RELEASE=1: $u.o still has ${g#*:}";; 2) return 1;; esac
    done
    for u in "${units[@]}"; do
        grep -qa 'obhid: start' "$t/obj-release/$u.o" && bad "RELEASE=1: $u.o still holds the string 'obhid: start'"
    done
    # 2. release == forced, release != default
    for u in "${units[@]}"; do
        cmp -s "$t/obj-release/$u.o" "$t/obj-forced/$u.o" || bad "RELEASE=1: $u.o differs from the object compiled with -DRELEASE: the unit does not see the generated build_cfg.h"
        cmp -s "$t/obj-release/$u.o" "$t/obj-default/$u.o" && bad "RELEASE=1: $u.o is the same as the default object: its #ifndef RELEASE gate removes nothing"
    done
    # 3. default objects
    has_sym "$t/obj-default/el2_obhid.o" el2_obhid_test_hvc; case $? in 1) bad "default: el2_obhid.o lacks el2_obhid_test_hvc";; 2) return 1;; esac
    has_sym "$t/obj-default/dbg/dbg_mon.o" cmd_obhid; case $? in 1) bad "default: dbg_mon.o lacks cmd_obhid";; 2) return 1;; esac
    has_sym "$t/obj-default/el2_guest.o" el2_obhid_test_hvc; case $? in 1) bad "default: el2_guest.o does not call el2_obhid_test_hvc";; 2) return 1;; esac
    grep -qa 'obhid: start' "$t/obj-default/dbg/dbg_mon.o" || bad "default: dbg_mon.o lacks the string 'obhid: start'"
    return 0
}

command -v "$nm" >/dev/null 2>&1 || { echo "check_release_gate: FAIL: $nm not found"; exit 1; }
command -v clang >/dev/null 2>&1 || { echo "check_release_gate: FAIL: clang not found"; exit 1; }

copy_tree "$scratch/tree" || { echo "check_release_gate: FAIL: cannot copy the tree"; exit 1; }
run_checks "$scratch/tree"
[ "$fail" = 0 ] && echo "check_release_gate: RELEASE=1 objects: no el2_obhid_test_hvc, no cmd_obhid, no 'obhid: start', each equal to the -DRELEASE object; default objects keep all three"

if [ "${CHECK_RELEASE_GATE_NO_SELFTEST:-0}" != 1 ] && [ "$fail" = 0 ]; then
    # 4. self-test: one unit at a time loses the include of the generated header
    for u in "${units[@]}"; do
        t=$scratch/mut-$(basename "$u")
        copy_tree "$t" || { bad "self-test: cannot copy the tree"; continue; }
        f=$t/openboot/src/$u.c
        # el2_obhid.c gets the header through el2_obhid.h (a line of its own would move every line of the unit, and the default object
        # is held byte-identical); el2_obhid.h is therefore emptied of the include in every mutant, and the other units lose their own
        if [ "$u" != el2_obhid ] && ! grep -q 'release_gate.h' "$f"; then bad "self-test: $u.c does not include release_gate.h (nothing to remove)"; continue; fi
        grep -q 'release_gate.h' "$t/openboot/src/el2_obhid.h" || { bad "self-test: el2_obhid.h does not include release_gate.h"; continue; }
        sed -i '/release_gate\.h/d' "$f" "$t/openboot/src/el2_obhid.h"
        out=$( fail=0; run_checks "$t" 2>&1; echo "rc=$fail" )   # a subshell: its failures are the expected result here
        rc=${out##*rc=}
        if [ "$rc" = 0 ]; then bad "self-test: $u.c without the include of release_gate.h was accepted"
        elif ! grep -q "$(basename "$u").o" <<<"$out"; then bad "self-test: the failure for $u.c does not name $(basename "$u").o: $out"
        fi
    done
    # a missing tool and a missing object must fail
    ( LLVM_NM=/nonexistent/llvm-nm CHECK_RELEASE_GATE_NO_SELFTEST=1 bash "$0" >/dev/null 2>&1 ) && bad "self-test: a missing llvm-nm was accepted"
    t=$scratch/tree
    saved=$fail; fail=0
    rm -f "$t/obj-release/el2_obhid.o"
    ( has_sym "$t/obj-release/el2_obhid.o" el2_obhid_test_hvc ) >/dev/null 2>&1; rc=$?
    fail=$saved
    [ "$rc" = 2 ] || bad "self-test: a missing object was not reported (rc $rc)"
    [ "$fail" = 0 ] && echo "check_release_gate: self-test: a unit without the generated header, a missing llvm-nm and a missing object all fail"
fi

[ "$fail" = 0 ] && echo "check_release_gate: PASS"
exit "$fail"
