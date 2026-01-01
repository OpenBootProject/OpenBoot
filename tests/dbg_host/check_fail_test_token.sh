#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# An image that is not an OB_FAIL_TEST build holds no `OBFAILTEST:` token (el2_guest.c ob_fail_test_token); tools/obpack.py verify refuses an
# image that does, so an installable object never raises a failure 20 s after the launch. Usage: check_fail_test_token.sh [image]
# (default openboot/build/openboot.bin). Final line `check_fail_test_token: PASS ...`, `FAIL ...` or `SKIP no image`.
set -u
here=$(cd "$(dirname "$0")" && pwd)
img=${1:-$here/../../openboot/build/openboot.bin}
cfg=$here/../../openboot/build/dbg_cfg.h
fail() { echo "check_fail_test_token: FAIL $*"; exit 1; }

# self-test: the grep sees a planted token and not its absence
t=$(mktemp -d) || fail "mktemp"; trap 'rm -rf "$t"' EXIT
head -c 4096 /dev/zero > "$t/clean"; { head -c 100 /dev/zero; printf 'OBFAILTEST:4:'; head -c 100 /dev/zero; } > "$t/planted"
grep -aq 'OBFAILTEST:' "$t/planted" || fail "self-test: a planted token is not seen"
! grep -aq 'OBFAILTEST:' "$t/clean" || fail "self-test: a clean file shows a token"

[ -f "$img" ] || { echo "check_fail_test_token: SKIP no image"; exit 0; }
want=0
grep -q '^#define OB_FAIL_TEST ' "$cfg" 2> /dev/null && want=1
n=$(grep -ac 'OBFAILTEST:' "$img")
if [ "$want" = 1 ]; then
    [ "$n" -ge 1 ] || fail "$img is built with OB_FAIL_TEST but holds no token: the linker dropped it, the install-path check cannot see it"
    echo "check_fail_test_token: PASS test build, token present ($n line)"
else
    [ "$n" -eq 0 ] || fail "$img holds the OB_FAIL_TEST token but build/dbg_cfg.h has no OB_FAIL_TEST"
    echo "check_fail_test_token: PASS no token"
fi
