#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# Self-test of the stale-phrase loop in check_readme_ids.sh (FR2-TEXT, AU-README-fix1 L-2): a stale phrase planted in the AU sections or in the
# unresolved-id table must fail the guard; the same phrase inside the dated "## Stream A run 2026-11-11" history block is tolerated.
set -u
here=$(cd "$(dirname "$0")" && pwd)
src="$here/../../win/gpu/agxkmd"
t=$(mktemp -d)
trap 'rm -rf "$t"' EXIT
fail=0
mkdir -p "$t/win/gpu/agxkmd"
ln -s "$src/core" "$t/win/gpu/agxkmd/core"
r="$t/win/gpu/agxkmd/README.md"
expect() { # name want_rc
    bash "$here/check_readme_ids.sh" "$r" >/dev/null 2>&1
    rc=$?
    if [ "$rc" -ne "$2" ]; then echo "check_readme_ids selftest FAIL $1: rc=$rc want $2"; fail=1; fi
}
cp "$src/README.md" "$r";                      expect clean 0
cp "$src/README.md" "$r"; echo 'so the table is zero' >> "$r";                 expect stale_at_end_of_file 1
awk '{print} /^## Amendment run 2026-11-11 \(AU1-AU3\)/{print "when the AU1 tasks land"}' "$src/README.md" > "$r"; expect stale_in_au_section 1
awk '{print} /^## Stream A run 2026-11-11/{print "stay zero (U-12)"}' "$src/README.md" > "$r"; expect stale_in_dated_block_tolerated 0
# FR3-LOWS L-B guards: the AU4 / fix-round rows, the build-results section, the stated test count and the stale class (a) / count text
grep -v '^| AU4-3 |' "$src/README.md" > "$r";                                                  expect missing_au4_3_row 1
grep -v '^| FR3-LOWS |' "$src/README.md" > "$r";                                               expect missing_fr3_lows_row 1
grep -v '^## Build results' "$src/README.md" > "$r";                                           expect missing_build_results 1
sed 's/\*\*548 tests in 16 groups\*\*/**549 tests in 16 groups**/' "$src/README.md" > "$r";    expect wrong_test_total 1
cp "$src/README.md" "$r"; echo '461 tests at the AU-README commit; ends with' >> "$r";        expect stale_test_count 1
cp "$src/README.md" "$r"; echo 'class (a) kept for every firmware buffer' >> "$r";            expect stale_class_a 1
cp "$src/README.md" "$r"; echo 'fixed' >> "$r";                                                expect clean_again 0
# A9-TEXT-fix1 qualifier guard, planted in a copied core (every "HWQ-A18 add. 6" must name item 3 and unk-Q3-r4, across line breaks too)
t2="$t/copy"; mkdir -p "$t2/win/gpu/agxkmd"; cp -r "$src/core" "$t2/win/gpu/agxkmd/core"; cp "$src/README.md" "$t2/win/gpu/agxkmd/README.md"
expect2() { # name want_rc
    bash "$here/check_readme_ids.sh" "$t2/win/gpu/agxkmd/README.md" >/dev/null 2>&1
    rc=$?
    if [ "$rc" -ne "$2" ]; then echo "check_readme_ids selftest FAIL $1: rc=$rc want $2"; fail=1; fi
}
expect2 qualifier_clean 0
cp "$src/core/agx_fwinit.h" "$t2/win/gpu/agxkmd/core/agx_fwinit.h"
sed -i 's/HWQ-A18 add\. 6 item 3 (unk-Q3-r4)/HWQ-A18 add. 6 item 3/' "$t2/win/gpu/agxkmd/core/agx_fwinit.h"; expect2 qualifier_dropped 1
cp "$src/core/agx_fwinit.h" "$t2/win/gpu/agxkmd/core/agx_fwinit.h"
sed -i 's/HWQ-A18 add\. 6 item 3 (unk-Q3-r4)/HWQ-A18 addendum 6/' "$t2/win/gpu/agxkmd/core/agx_fwinit.h"; expect2 addendum_without_item 1
cp "$src/core/agx_fwinit.h" "$t2/win/gpu/agxkmd/core/agx_fwinit.h"
sed -i '/HWQ-A18 add\. 6 item 3 (unk-Q3-r4)/s/add\. 6 item 3 (unk-Q3-r4)/add. 6 item 3/' "$t2/win/gpu/agxkmd/core/agx_rtkit.h"; expect2 qualifier_dropped_across_line_break 1
cp "$src/core/agx_rtkit.h" "$t2/win/gpu/agxkmd/core/agx_rtkit.h"; expect2 qualifier_restored 0
[ $fail -eq 0 ] && echo "check_readme_ids selftest: ok"
exit $fail
