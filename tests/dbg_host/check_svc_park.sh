#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# The thermal guard must run while Windows owns the trackpad. After the obhid claim the input service core parks in park() (openboot/src/input_loop.c); the CPPC applier,
# the guard, PSC and the fans run from cpuperf_svc_hook on that core, so park() must go on calling it, or the vCPU dead-man drops every cluster to idx 0 once obhid.sys loads.
#  S1  the body of park() holds a loop (`for (;;)`, `while (1)`, `while (true)`) that calls both `el2_usbpt_kick_poll();` and `cpuperf_svc_hook();` (comments do not count).
#  S2  park() calls none of ui_mtp_service, input_cmd_poll, input_poll_once: a parked core never touches the MTP mailbox, the FIFO or the command ring again.
#  Self-test (first): svc_park_bad/ holds three mutants of park(): (a) the hook removed (it stays in a comment), (b) the hook outside the loop, (c) ui_mtp_service added.
#  Each must fail the check.
# Final line: `check_svc_park: PASS` or `check_svc_park: FAIL svc-park: <reason>`.
# Usage: check_svc_park.sh [srcfile]   (default openboot/src/input_loop.c)
set -uo pipefail
here=$(cd "$(dirname "$0")" && pwd)
src=${1:-$here/../../openboot/src/input_loop.c}

# The code of park() with the comments taken out, one output line per source line; nothing when park() is not defined in the file.
park_body() {
    awk '
        BEGIN { cm = 0; inbody = 0 }
        {
            l = $0; out = ""
            while (length(l)) {
                if (cm) {
                    i = index(l, "*/")
                    if (!i) { l = ""; break }
                    l = substr(l, i + 2); cm = 0; continue
                }
                i = index(l, "/*"); j = index(l, "//")
                if (j && (!i || j < i)) { out = out substr(l, 1, j - 1); l = ""; break }
                if (i) { out = out substr(l, 1, i - 1); l = substr(l, i + 2); cm = 1; continue }
                out = out l; l = ""
            }
            if (out ~ /[ \t*]park\(void\)[ \t]*$/ && out ~ /^static /) inbody = 1
            if (inbody) print out
            if (inbody && out ~ /^}/) exit
        }' "$1"
}

# The text of every loop in the body on stdin, from the loop keyword to the brace that closes it.
loops() {
    awk '
        !inloop && /(for \(;;\)|while \(1\)|while \(true\))/ { inloop = 1; depth = 0; seen = 0 }
        inloop {
            print
            n = gsub(/{/, "{"); m = gsub(/}/, "}")
            if (n) seen = 1
            depth += n - m
            if (seen && depth <= 0) inloop = 0
        }'
}

check() { # file -> prints the reason on failure
    local body loop w
    body=$(park_body "$1")
    [ -n "$body" ] || { echo "svc-park: park() is not defined in $1"; return 1; }
    for w in ui_mtp_service input_cmd_poll input_poll_once; do
        if grep -qw "$w" <<<"$body"; then echo "svc-park: park() calls $w"; return 1; fi
    done
    loop=$(loops <<<"$body")
    grep -q 'el2_usbpt_kick_poll();' <<<"$loop" || { echo "svc-park: park() loop does not call el2_usbpt_kick_poll"; return 1; }
    grep -q 'cpuperf_svc_hook();' <<<"$loop" || { echo "svc-park: park() does not call cpuperf_svc_hook"; return 1; }
    return 0
}

n=0
for f in "$here"/svc_park_bad/planted_*.c; do
    [ -e "$f" ] || continue
    n=$((n + 1))
    if check "$f" >/dev/null; then echo "check_svc_park: FAIL self-test: $(basename "$f") not detected"; exit 1; fi
done
[ "$n" -eq 3 ] || { echo "check_svc_park: FAIL self-test: $n mutants found, 3 expected"; exit 1; }
if ! why=$(check "$src"); then echo "check_svc_park: FAIL $why"; exit 1; fi
echo "check_svc_park: PASS (self-test $n/$n)"
