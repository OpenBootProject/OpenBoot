#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# tools/nvme_r1_replay.sh on each R1 report fixture: the replay of its extracted GPT writes through the window guard and the validate policy must end
# in the outcome the report's verdict names (refuse, validate or owner). The fixtures are of the G2a-era disk of gen_reh_fixtures.sh, so the window is
# the one of their log. Usage: check_r1_replay.sh
set -uo pipefail
here=$(cd "$(dirname "$0")" && pwd)
fx=$here/fixtures
tmp=$(mktemp -d); trap 'rm -rf "$tmp"' EXIT
fail() { echo "check_r1_replay: FAIL $1"; exit 1; }

for f in nogpt:refuse winattr:validate identical:validate pmbr:owner apple:owner flushsplit:owner; do
    name=${f%%:*} want=${f##*:}
    win=$(sed -n 's/^nvme-med: window first=0x\([0-9a-f]*\) last=0x\([0-9a-f]*\) ok.*/\1,\2/p' "$fx/reh_$name.log")
    [ -n "$win" ] || fail "$name: no window line in the log"
    out=$(bash "$here/../../tools/nvme_r1_replay.sh" "$fx/reh_s1_hex.txt" "$fx/reh_$name.log" "$tmp/$name" --window "$win") || fail "$name: $(printf '%s\n' "$out" | tail -n 3 | tr '\n' ' ')"
    printf '%s\n' "$out" | grep -q "outcome=$want report=$want\$" || fail "$name: want outcome=$want, got $(printf '%s\n' "$out" | grep 'outcome=')"
done
# the refusal REASON is compared too, not only the verdict: the report of the apple case names "apple-slot 1"; a report that names another reason must fail
for f in apple:apple-slot pmbr:pmbr flushsplit:flush-split; do
    name=${f%%:*} reason=${f##*:}
    d=$tmp/$name
    grep -q "^owner: .*$reason" "$d/r1-report.md" || fail "$name: the report names no owner reason '$reason'"
    sed "s/$reason/other-reason/g" "$d/r1-report.md" > "$d/r1-report-doctored.md"
    out=$("$here/build/nvme_r1_replay" "$fx/reh_s1_hex.txt" "$d" "$d/r1-report-doctored.md" --window "$(sed -n 's/^nvme-med: window first=0x\([0-9a-f]*\) last=0x\([0-9a-f]*\) ok.*/\1,\2/p' "$fx/reh_$name.log")" || true)
    printf '%s\n' "$out" | tail -n 1 | grep -q '^r1-replay: FAIL' || fail "$name: a report with another owner reason still passes"
done
echo "check_r1_replay: ok"
