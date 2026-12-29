#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# Static guards for two MSVC/cmd hazards the host compiler cannot show (final-review-2 M-1, N-3). Reads files only.
#  1. tools/win/build-agxkmd.sh: the cmd cleanup line must wrap every "if" in its own parentheses. In cmd everything after "&"
#     on an IF line belongs to the IF body, so an unwrapped chain skips every rmdir once C:\build\agxkmd exists.
#  2. win/gpu/agxkmd/core/*.c and shared/agx/*.c: no 32-bit shift (1u << n, 1U << n) as an argument of md_put (MSVC C4334 under /W4 /WX; clang is silent).
set -euo pipefail
here=$(cd "$(dirname "$0")/../.." && pwd)
fail=0
script=$here/tools/win/build-agxkmd.sh
line=$(grep -F 'rmdir /s /q' "$script" | grep -F 'ssh ' || true)
if [ -z "$line" ]; then echo "check_build_script: no ssh cleanup line found in $script"; fail=1; else
  total=$(printf '%s\n' "$line" | grep -oE "(^|[ (&'])if " | wc -l || true)
  wrapped=$(printf '%s\n' "$line" | grep -oE "(^|[ &'])\(if " | wc -l || true)
  if [ "$total" -eq 0 ] || [ "$total" -ne "$wrapped" ]; then
    echo "check_build_script: cleanup line has $total IFs but $wrapped parenthesised groups (cmd would fold the rest into the first IF)"; fail=1
  fi
fi
if grep -nE 'md_put\([^;]*[0-9]+[uU]?[lL]?[uU]? *<<' "$here"/win/gpu/agxkmd/core/*.c "$here"/shared/agx/*.c | grep -vE '[0-9]+[uU]?[lL][lL][uU]? *<<|\(uint64_t\) *1 *<<'; then
  echo "check_build_script: 32-bit shift passed to md_put (MSVC C4334); use a 64-bit shift"; fail=1
fi
[ "$fail" -eq 0 ] && echo "check_build_script: ok"
exit "$fail"
