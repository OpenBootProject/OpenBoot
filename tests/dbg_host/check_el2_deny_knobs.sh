#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# EL2_DENY_LO and EL2_DENY_HI (the bisect knobs of the deny set, openboot/Makefile) are validated at build time: plain non-negative
# decimals of at most six digits (no sign, no octal-looking leading zero, no text) with LO <= HI; anything else fails the build before
# a compiler runs. A negative value used to compare as unsigned and deny nothing without a word. Usage: check_el2_deny_knobs.sh
set -u
here=$(cd "$(dirname "$0")" && pwd)
mk=$here/../../openboot
rc=0

parse() { make -n -C "$mk" "$@" 2>&1; }

bad() {
    local out
    out=$(parse "$@")
    if ! grep -q 'EL2_DENY_.*\(must be\|LO <= HI\)' <<<"$out"; then
        echo "check_el2_deny_knobs: $* was not refused at parse time: $(head -c 300 <<<"$out")" >&2
        rc=1
    fi
}

good() {
    local out
    out=$(parse "$@")
    if grep -q 'EL2_DENY_' <<<"$out" && grep -q '\*\*\*' <<<"$out"; then
        echo "check_el2_deny_knobs: $* was refused: $(head -c 300 <<<"$out")" >&2
        rc=1
    fi
}

bad EL2_DENY_LO=-1
bad EL2_DENY_HI=-5
bad EL2_DENY_LO=abc
bad EL2_DENY_HI=
bad EL2_DENY_LO=08
bad EL2_DENY_HI=1e3
bad EL2_DENY_LO=1234567
bad EL2_DENY_LO=10 EL2_DENY_HI=9
bad EL2_DENY_LO=1 EL2_DENY_HI=0
good
good EL2_DENY_LO=0 EL2_DENY_HI=0
good EL2_DENY_LO=5 EL2_DENY_HI=5
good EL2_DENY_LO=0 EL2_DENY_HI=33
good EL2_DENY_LO=33 EL2_DENY_HI=65
good EL2_DENY_LO=0 EL2_DENY_HI=100000
[ "$rc" -eq 0 ] && echo "check_el2_deny_knobs: bad LO/HI refused at build time, good ones parse"
exit $rc
