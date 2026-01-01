#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# tools/nvme_reh_report.py must give the policy verdict of each R1 fixture, and the fixtures must be what the rehearsal build's own
# formatters print (gen_reh_fixtures.sh over the gfx_m5 fixture). Usage: check_reh_report.sh
set -uo pipefail
here=$(cd "$(dirname "$0")" && pwd)
tool=$here/../../tools/nvme_reh_report.py
fx=$here/fixtures
tmp=$(mktemp -d); trap 'rm -rf "$tmp"' EXIT
fail() { echo "check_reh_report: FAIL $1"; exit 1; }

bash "$fx/gen_reh_fixtures.sh" "$tmp/gen" || fail "the fixture generator failed"
for f in reh_s1_hex.txt reh_nogpt.log reh_winattr.log reh_identical.log reh_pmbr.log reh_apple.log reh_flushsplit.log reh_full.log; do
    cmp -s "$tmp/gen/$f" "$fx/$f" || fail "$f is not what gen_reh_fixtures.sh prints"
done

# report <name> [extra tool args]: the report of one fixture in $tmp/<name>.md; its last line is checked by the callers
report() {
    local name=$1; shift
    python3 -I "$tool" --s1 "$fx/reh_s1_hex.txt" --log "$fx/reh_$name.log" -o "$tmp/$name.md" "$@" || fail "$name: the tool failed"
}
last() { tail -n 1 "$tmp/$1.md"; }

report nogpt;      [ "$(last nogpt)" = "reh-report: verdict=refuse findings=0 truncated=0" ] || fail "nogpt: $(last nogpt)"
report winattr;    [[ "$(last winattr)" == "reh-report: verdict=validate findings=0 "* ]] || fail "winattr: $(last winattr)"
report identical;  [[ "$(last identical)" == "reh-report: verdict=validate "* ]] && grep -q 'identical-only' "$tmp/identical.md" || fail "identical: $(last identical)"
report pmbr;       [[ "$(last pmbr)" == "reh-report: verdict=owner "* ]] || fail "pmbr: $(last pmbr)"
report apple;      [[ "$(last apple)" == "reh-report: verdict=owner findings=1 "* ]] || fail "apple: $(last apple)"
report flushsplit; [[ "$(last flushsplit)" == "reh-report: verdict=owner "* ]] && grep -q 'flush-split' "$tmp/flushsplit.md" || fail "flushsplit: $(last flushsplit)"
report full;       [[ "$(last full)" == *" truncated=1" ]] || fail "full: $(last full)"

# A cut totals line must stop the tool, not read as "no writes".
sed 's/^\(nvme-reh: totals PMBR=0\/0 PGPT-H=1\/1 PGPT-E=1\/1 BGPT-E=1\/1 BGPT-H=1\/1\) .*/\1/' "$fx/reh_apple.log" > "$tmp/cut.log"
grep -q 'BGPT-H=1/1$' "$tmp/cut.log" || fail "cut: the totals line was not cut"
python3 -I "$tool" --s1 "$fx/reh_s1_hex.txt" --log "$tmp/cut.log" -o "$tmp/cut.md" 2>/dev/null && fail "cut totals line was accepted"
# An Apple-slot change that Setup reverts afterwards still gives owner: append S1's two array blocks and count them.
{ sed 's/^\(nvme-reh: totals .*PGPT-E=\)1\/1\( BGPT-E=\)1\/1/\12\/2\22\/2/' "$fx/reh_apple.log"
  sed -n -e 's/^gpt-hex: 2 lba=/nvme-reh: blk 90 lba=/p' -e 's/^gpt-hex: 6 lba=/nvme-reh: blk 91 lba=/p' "$fx/reh_s1_hex.txt"; } > "$tmp/rev.log"
python3 -I "$tool" --s1 "$fx/reh_s1_hex.txt" --log "$tmp/rev.log" -o "$tmp/rev.md" || fail "rev: the tool failed"
[[ "$(last rev)" == "reh-report: verdict=owner "* ]] || fail "reverted apple change: $(last rev)"

grep -n '^## ' "$tmp/winattr.md" | cut -d: -f2- | paste -sd'|' > "$tmp/sections.txt"
[ "$(cat "$tmp/sections.txt")" = "## Build|## Totals|## Order|## GPT writes|## Statements|## Findings|## Policy" ] || fail "sections: $(cat "$tmp/sections.txt")"
grep -q '^S6: measured: .*slot 7' "$tmp/winattr.md" || fail "winattr: S6 does not name slot 7"

report winattr --extract-gpt "$tmp/x"
[ "$(stat -c %s "$tmp/x/r1_gpt_writes.bin")" = $((4 * (4 + 8 + 4096))) ] || fail "r1_gpt_writes.bin is not 4 records"
want=$'seq 3 0xe8f5c24\nseq 4 0xe8f5c28\nseq 5 0x2\nseq 6 0x1\nseq 1 flush'
[ "$(cat "$tmp/x/r1_order.txt")" = "$want" ] || fail "r1_order.txt: $(cat "$tmp/x/r1_order.txt")"
echo "check_reh_report: PASS"
