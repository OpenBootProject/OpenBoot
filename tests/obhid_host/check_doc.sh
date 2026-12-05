#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# docs/obhid-debug.md must agree with the driver where the two touch: obhid unregisters in ReleaseHardware only
# (D0Exit keeps the page registered, the probe block counts D0 transitions), and parent-plan task numbers carry P:.
set -u
top=$(cd "$(dirname "$0")/../.." && pwd)
doc=$top/docs/obhid-debug.md
drv=$top/win/input/obhid/kmdf/obhid_drv.c
rc=0
bad() { echo "check_doc: FAIL: $*" >&2; rc=1; }

grep -qF 'obhid unregisters in ReleaseHardware only (D0Exit stops the poll timer and keeps the page registered' "$doc" \
    || bad "section 1 does not say obhid unregisters in ReleaseHardware only"
grep -qE 'unregisters in D0Exit' "$doc" && bad "doc says obhid unregisters in D0Exit"

# the code side of the claim: obhid_dbg_stop is called from ReleaseHardware and not from D0Exit
awk '/^[A-Za-z].*ObhidEvtD0Exit\(/{f=1} f&&/obhid_dbg_stop/{n++} f&&/^}/{f=0} END{exit n?1:0}' "$drv" \
    || bad "obhid_drv.c calls obhid_dbg_stop in ObhidEvtD0Exit"
awk '/^[A-Za-z].*ObhidEvtReleaseHardware\(/{f=1} f&&/obhid_dbg_stop/{n++} f&&/^}/{f=0} END{exit n?0:1}' "$drv" \
    || bad "obhid_drv.c does not call obhid_dbg_stop in ObhidEvtReleaseHardware"

# rlen is the requested report buffer length (packet->reportBufferLen at entry), not the length completed (final review M2)
grep -qF 'the requested report length (reportBufferLen at entry)' "$doc" \
    || bad "doc does not say rlen is the requested report length (reportBufferLen at entry)"
grep -qF 'the length completed' "$doc" && bad "doc says rlen is the length completed"

# the RELEASE gate is real (final-review-4 M1): the doc names the header that carries it and the check that pins it, both exist
grep -qF 'openboot/src/release_gate.h' "$doc" && [ -f "$top/openboot/src/release_gate.h" ] \
    || bad "doc section 6 does not name openboot/src/release_gate.h, or the file is missing"
grep -qF 'tests/dbg_host/check_release_gate.sh' "$doc" && [ -f "$top/tests/dbg_host/check_release_gate.sh" ] \
    || bad "doc section 6 does not name tests/dbg_host/check_release_gate.sh, or the file is missing"
grep -qF 'the two mailbox words and the monitor `obhid` read are under' "$doc" && bad "doc says the mailbox words are under #ifndef RELEASE (they are in every build)"
grep -qF 'already excludes all of it' "$doc" && bad "doc section 7 says a release build already excludes all of it (host_attached, obhid_test and the inject routing stay)"
grep -qF 'removes only part of it' "$doc" || bad "doc section 7 does not say a release build removes only part of the debug path"

if grep -nE '(^|[^:A-Za-z0-9_])T(9|10|13|16|30)\b' "$doc" >&2; then bad "bare T<n> without P: prefix (lines above)"; fi
grep -q 'see UNRESOLVED' "$doc" && bad "dangling UNRESOLVED reference"
# docs/obhid.md (P:T20): the sections Layout, Build, Test input and Stages exist in that order; Layout, Test input and Stages are one
# short paragraph each that points at D§ and the plan instead of repeating the design; every repo path they name exists.
obh=$top/docs/obhid.md
order=$(grep -n -E '^## (Layout|Build|Test input|Stages)$' "$obh" | sed 's/^[0-9]*:## //' | tr '\n' ',')
[ "$order" = "Layout,Build,Test input,Stages," ] || bad "docs/obhid.md sections are '$order', want Layout,Build,Test input,Stages"
for sec in Layout "Test input" Stages; do
    body=$(awk -v h="## $sec" '$0 == h { on = 1; next } /^## / { on = 0 } on' "$obh")
    [ -n "$body" ] || { bad "docs/obhid.md section $sec is empty"; continue; }
    [ "$(printf '%s\n' "$body" | grep -c .)" -le 12 ] || bad "docs/obhid.md section $sec is longer than 12 lines (no duplicated design text)"
    printf '%s\n' "$body" | grep -qF 'D§' || bad "docs/obhid.md section $sec does not point at a D§ section"
    printf '%s\n' "$body" | grep -qE 'plan|Task [0-9]|P:T[0-9]' || bad "docs/obhid.md section $sec does not point at the plan"
    for path in $(printf '%s\n' "$body" | grep -oE '`(win|openboot|tools|tests|docs)/[A-Za-z0-9_./-]+`' | tr -d '`'); do
        [ -e "$top/$path" ] || bad "docs/obhid.md section $sec names $path, which does not exist"
    done
done
grep -qF 'D§' "$obh" && ! grep -qF 'the working notes' "$obh" && bad "docs/obhid.md does not say where D§ is defined"

[ $rc = 0 ] && echo "check_doc: ok"
exit $rc
