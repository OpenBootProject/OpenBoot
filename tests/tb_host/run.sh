#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# Host tests of the Thunderbolt core (openboot/src/tbcore and the TB files in openboot/src/soc/t6050).
# Each test_*.c names the sources it needs in a header line
#   // TB_SOURCES: a.c b.c        (a name is looked up in tbcore first, then in soc/t6050, then in tbsvc; the line may be absent or empty)
# Optional second header line  // TB_TESTSRC: fabsim.c  names helper sources in tests/tb_host.
# A test returns non-zero from main() on failure. Exit status is non-zero if any test fails to build or run.
set -u
cd "$(dirname "$0")" || exit 2
CORE=../../openboot/src/tbcore
SOC=../../openboot/src/soc/t6050
SVC=../../openboot/src/tbsvc
CC=${CC:-cc}
OUT=${TB_BUILD:-build}
mkdir -p "$OUT"
fail=0; n=0
for t in test_*.c; do
	[ -e "$t" ] || continue
	n=$((n+1)); name=${t%.c}
	srcs=""
	for s in $(sed -n 's|^// *TB_SOURCES:||p' "$t" | head -1); do
		if [ -e "$CORE/$s" ]; then srcs="$srcs $CORE/$s"; elif [ -e "$SOC/$s" ]; then srcs="$srcs $SOC/$s"; else srcs="$srcs $SVC/$s"; fi
	done
	for s in $(sed -n 's|^// *TB_TESTSRC:||p' "$t" | head -1); do srcs="$srcs $s"; done
	# shellcheck disable=SC2086
	if ! $CC -std=c99 -Wall -Werror -I"$CORE" -I"$SOC" -I"$SVC" -I. ${TB_CFLAGS:-} -o "$OUT/$name" "$t" $srcs; then
		echo "FAIL (build) $name"; fail=1; continue
	fi
	if "$OUT/$name"; then echo "PASS $name"; else echo "FAIL (run) $name"; fail=1; fi
done
# Python host tests (test_*.py) run after the C tests; absent = nothing to do
for t in test_*.py; do
	[ -e "$t" ] || continue
	n=$((n+1)); name=${t%.py}
	if python3 "$t" >"$OUT/$name.log" 2>&1; then echo "PASS $name"; else echo "FAIL (run) $name (see $OUT/$name.log)"; fail=1; fi
done
[ "$n" -gt 0 ] || { echo "no tests found"; exit 1; }
if [ $fail -eq 0 ]; then echo "tb_host: ALL PASS ($n)"; else echo "tb_host: FAILED"; fi
exit $fail
