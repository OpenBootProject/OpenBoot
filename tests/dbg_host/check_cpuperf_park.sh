#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# Every wfe park loop of the boot flow (el2_guest.c, uefi_launch.c, nvme_s1.c) that can be reached after cpuperf_boot has handed the
# policy over must call cpuperf_park_hook() on the line(s) just before the wfe, because no vCPU ticks on those paths (design.md 26.4
# correction 2, task B8-TICK-fix2, review R1). A new bare wfe loop fails this check unless it is listed in EXEMPT with a reason.
#   P1  each code line `wfe` (comments stripped) has cpuperf_park_hook() within the 3 lines above it.
#   P3  the hook is never the lone body of a brace-less `for (;;)` (it would swallow the wfe: found while fixing, the loop became a hot spin).
#   P2  self-test: a copy of el2_guest.c with one hook deleted must fail P1.
# Exempt: none (the WFI-trap loop of el2_guest.c waits with wfi in a ticking vCPU and has no wfe line).
# Final line: `check_cpuperf_park: PASS` or `check_cpuperf_park: FAIL <file:line>`.
# Usage: check_cpuperf_park.sh [src-dir]
set -uo pipefail
here=$(cd "$(dirname "$0")" && pwd)
src=${1:-$here/../../openboot/src}
EXEMPT=""   # entries "file:line-text" with a reason; empty on purpose
scan() { # dir -> prints failures
    local d=$1 f n=0
    for f in el2_guest.c uefi_launch.c nvme_s1.c; do
        awk -v F="$f" -v EX="$EXEMPT" '
            { line[NR] = $0; code = $0; sub(/\/\*.*\*\//, "", code); sub(/\/\/.*/, "", code); code_l[NR] = code }
            END {
                for (i = 1; i <= NR; i++) {
                    if (code_l[i] !~ /wfe[")]/) continue;
                    ok = 0
                    for (k = i - 3; k < i; k++) if (k >= 1 && code_l[k] ~ /cpuperf_park_hook\(\)/) ok = 1
                    if (!ok) print F ":" i
                    for (k = i - 3; k < i; k++) if (k >= 1 && code_l[k] ~ /cpuperf_park_hook\(\)/ && code_l[k-1] ~ /for \(;;\)[ \t]*$/) print F ":" k ":bodyless-for"
                }
            }' "$d/$f"
    done
}
bad=$(scan "$src")
cnt=$(grep -c 'wfe' "$src/el2_guest.c" "$src/uefi_launch.c" "$src/nvme_s1.c" | awk -F: '{s+=$2} END{print s}')
if [ -n "$bad" ]; then echo "check_cpuperf_park: FAIL $(echo $bad)"; exit 1; fi
tmp=$(mktemp -d); trap 'rm -rf "$tmp"' EXIT
for f in el2_guest.c uefi_launch.c nvme_s1.c; do cp "$src/$f" "$tmp/$f"; done
n=$(grep -n 'cpuperf_park_hook();' "$tmp/el2_guest.c" | sed -n 5p | cut -d: -f1)
sed -i "${n}d" "$tmp/el2_guest.c"
if [ -z "$(scan "$tmp")" ]; then echo "check_cpuperf_park: FAIL P2 mutant (hook deleted) not detected"; exit 1; fi
echo "check_cpuperf_park: PASS"
