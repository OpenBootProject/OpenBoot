#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# Gate on the infverif lines of an obhid verify.log (tools/win/vm/obhid-pkg.cmd). Testable without the VM:
# tests/obhid_host/test_infverif_gate.sh feeds it canned logs. usage: check-infverif-log.sh <verify.log>
# Required, each fails the gate with one line on stderr:
#   /u  : section "# infverif /u /v" ... "# infverif exit N": N = 0, "Checked 1 INF", "INF is VALID", no ERROR line.
#   /w  : section "# infverif /w /v" ... "# infverif /w exit N": "Checked 1 INF", N != 0, "INF is NOT VALID" and exactly one
#         failure line, ERROR(2084) (service binary mshidkmdf.sys without CopyFiles: the self-contained INF for WinPE, which has
#         no INF\MsHidKmdf.inf, cannot have one). A /w that passes, crashes, prints nothing or has any other failure line fails.
set -u
log=${1:?usage: check-infverif-log.sh <verify.log>}
[ -s "$log" ] || { echo "infverif gate: no log $log" >&2; exit 1; }
tr -d '\r' < "$log" > "${TMPDIR:-/tmp}/ivg.$$"
trap 'rm -f "${TMPDIR:-/tmp}/ivg.$$"' EXIT
l=${TMPDIR:-/tmp}/ivg.$$
fail() { echo "infverif gate: $*" >&2; exit 1; }
sec() { # start-regex end-regex: lines from the start line to the end line inclusive; nothing unless both exist
    awk -v s="$1" -v e="$2" '$0 ~ s {on=1; buf=""} on {buf = buf $0 "\n"} on && $0 ~ e {print buf; found=1; exit} END {}' "$l"
}
u=$(sec '^# infverif /u /v' '^# infverif exit [0-9]+')
[ -n "$u" ] || fail "no complete /u section (header and '# infverif exit N')"
w=$(sec '^# infverif /w /v' '^# infverif /w exit [0-9]+')
[ -n "$w" ] || fail "no complete /w section (header and '# infverif /w exit N'): infverif /w did not run or the log is cut"

uexit=$(sed -n 's/^# infverif exit \([0-9][0-9]*\).*/\1/p' <<<"$u" | tail -1)
[ "$uexit" = 0 ] || fail "infverif /u exit $uexit"
grep -q '^Checked 1 INF' <<<"$u" || fail "infverif /u did not check the INF (no 'Checked 1 INF')"
grep -q '^INF is VALID' <<<"$u" || fail "infverif /u did not report 'INF is VALID'"
grep -q '^ERROR' <<<"$u" && fail "infverif /u reported an error"

wexit=$(sed -n 's/^# infverif \/w exit \([0-9][0-9]*\).*/\1/p' <<<"$w" | tail -1)
grep -q '^Checked 1 INF' <<<"$w" || fail "infverif /w did not check the INF (crash or not run): $(sed -n 2,4p <<<"$w" | tr '\n' ' ')"
[ "$wexit" != 0 ] || fail "infverif /w exit 0: the INF passes /w now; the 2084 expectation in obhid.inf/docs is stale"
grep -q '^INF is NOT VALID' <<<"$w" || fail "infverif /w exit $wexit without 'INF is NOT VALID'"
errs=$(grep -E '^(ERROR|FATAL|Error)' <<<"$w" || true)
n=$(grep -c . <<<"$errs" || true)
[ "$n" = 1 ] && grep -q '^ERROR(2084)' <<<"$errs" || fail "infverif /w failure lines are not exactly ERROR(2084): $errs"
echo "infverif gate: /u valid (exit 0); /w fails only ERROR(2084) (exit $wexit), as expected"
