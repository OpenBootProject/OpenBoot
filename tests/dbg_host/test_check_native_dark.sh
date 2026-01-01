#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# check_native_dark_selftest: a main-core object calling dbg_rsmdart_publish fails the check, a dbg/ caller passes, and a main-core object that only has a similar name passes.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
mkdir -p "$tmp/build/dbg"

printf 'extern int dbg_rsmdart_publish(void);\nint main_core_fn(void) { return dbg_rsmdart_publish(); }\n' >"$tmp/bad.c"
printf 'extern int dbg_rsmdart_program(void);\nint dbg_fn(void) { return dbg_rsmdart_program(); }\n' >"$tmp/dbg.c"
printf 'extern int dbg_rsmdart_publisher(void);\nint main_ok(void) { return dbg_rsmdart_publisher(); }\n' >"$tmp/ok.c"
clang -c -o "$tmp/build/bad.o" "$tmp/bad.c"
clang -c -o "$tmp/build/dbg/dbg_native.o" "$tmp/dbg.c"
clang -c -o "$tmp/build/ok.o" "$tmp/ok.c"

if NATIVE_DARK_OBJS="$tmp/build/dbg/dbg_native.o $tmp/build/bad.o" bash "$here/check_native_dark.sh" >"$tmp/bad.out" 2>&1; then
    echo "check_native_dark_selftest: a main-core caller of dbg_rsmdart_publish passed" >&2
    exit 1
fi
grep -q 'bad.o (not a dbg/ object) calls dbg_rsmdart_publish' "$tmp/bad.out" || { echo "check_native_dark_selftest: the failure does not name the caller" >&2; cat "$tmp/bad.out" >&2; exit 1; }
NATIVE_DARK_OBJS="$tmp/build/dbg/dbg_native.o $tmp/build/ok.o" bash "$here/check_native_dark.sh" >"$tmp/ok.out"
grep -q '^check_native_dark: PASS (2 objects, 1 dbg/ callers of dart-rsm)$' "$tmp/ok.out" || { echo "check_native_dark_selftest: no PASS line" >&2; cat "$tmp/ok.out" >&2; exit 1; }
echo "check_native_dark_selftest: PASS"
