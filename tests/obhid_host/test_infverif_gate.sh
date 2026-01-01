#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# Host test for tools/win/check-infverif-log.sh with canned verify.log texts (no VM).
set -u
root=$(cd "$(dirname "$0")/../.." && pwd)
gate=$root/tools/win/check-infverif-log.sh
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

U_OK='# infverif /u /v (universal INF rules, the gate)
Running in Verbose
Running Windows Driver INF check

Validating obhid.inf
WARNING(2084) in C:\build\obhid\pkg\release\obhid.inf, line 30: Service binary should reference a CopyFiles destination file.
INF is VALID

Checked 1 INF(s) in 0 m 0 s 6 ms
# infverif exit 0 '
W_OK='# infverif /w /v (Windows driver rules, informational)
Running in Verbose
Running Windows Driver INF check

Validating obhid.inf
ERROR(2084) in C:\build\obhid\pkg\release\obhid.inf, line 30: Service binary should reference a CopyFiles destination file.
INF is NOT VALID

Checked 1 INF(s) in 0 m 0 s 6 ms
# infverif /w exit 1627 '
TAIL='# Inf2Cat /os:10_NI_ARM64,10_GE_ARM64
Errors:
None'
mk() { printf '%s\n%s\n%s\n' "$1" "$2" "$TAIL" > "$tmp/$3.log"; }
good() { bash "$gate" "$tmp/$1.log" >/dev/null 2>&1 || { echo "gate rejected good log: $1"; exit 1; }; }
bad() { if bash "$gate" "$tmp/$1.log" >/dev/null 2>&1; then echo "gate accepted bad log: $1"; exit 1; fi; }

mk "$U_OK" "$W_OK" good; good good
mk "$U_OK" "" nowsec; bad nowsec
printf '%s\n%s\n' "$U_OK" "$TAIL" > "$tmp/nowsec2.log"; bad nowsec2
mk "$U_OK" "# infverif /w /v
# infverif /w exit 0 " emptyw; bad emptyw
mk "$U_OK" "# infverif /w /v
'infverif' is not recognized as an internal or external command
# infverif /w exit 9009 " crash; bad crash
mk "$U_OK" "# infverif /w /v
Application Error: infverif.exe stopped working
# infverif /w exit -1073741819 " crash2; bad crash2
mk "$U_OK" "${W_OK/INF is NOT VALID/INF is NOT VALID
ERROR(1199) in obhid.inf, line 12: something else}" extra; bad extra
mk "$U_OK" "${W_OK/ERROR(2084)/ERROR(1199)}" other; bad other
mk "$U_OK" "${W_OK/exit 1627/exit 0}" wexit0; bad wexit0
mk "$U_OK" "${W_OK/INF is NOT VALID/INF is VALID}" wvalid; bad wvalid
mk "$U_OK" "${W_OK/INF is NOT VALID/FATAL: infverif aborted}" nonvalid; bad nonvalid
mk "$U_OK" "${W_OK/ERROR(2084)/WARNING(2084)}" no2084; bad no2084
mk "${U_OK/exit 0/exit 1627}" "$W_OK" uexit; bad uexit
mk "${U_OK/INF is VALID/INF is NOT VALID}" "$W_OK" unv; bad unv
mk "${U_OK/WARNING(2084)/ERROR(2084)}" "$W_OK" uerr; bad uerr
mk "${U_OK/\# infverif exit 0/}" "$W_OK" nouexit; bad nouexit
: > "$tmp/empty.log"; bad empty
bad missing_file
echo "test_infverif_gate: PASS"
