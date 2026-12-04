#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# The host CLI runs the firmware's analyzer over raw ADT dumps:
#  1. the M5 Pro analysis fixture: every needed block has a node, exit 0;
#  2. a tree without /arm-io/aic: a needed block is missing, exit 1;
#  3. a truncated file: not an ADT, exit 2;
#  4. draft_passes_devgen_check: the --draft output for an unknown board is a valid schema-v1 descriptor (placed in
#     <tmp>/devices/<soc from its own soc line>/draft.toml, so the soc/directory rule holds, next to quirks.toml when the
#     tree has one) and `devgen.py --check` accepts it. The tree holds only the draft, so the shared-chip rule does not
#     meet j716s;
#  5. the symbol check of the analysis objects (check_devanalyze_syms.sh).
set -eu
here=$(cd "$(dirname "$0")" && pwd)
cd "$here"
root=$(cd ../.. && pwd)
make -s build/devanalyze >/dev/null
cli=build/devanalyze
fx=fixtures
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

fail() { echo "check_devanalyze: FAIL: $*"; exit 1; }
rc() { set +e; "$@" >"$tmp/out" 2>"$tmp/err"; local r=$?; set -e; echo "$r"; }

[ "$(rc $cli "$root/devices/t6050/j716s/adt.bin")" = 0 ] || fail "M5 Pro fixture should exit 0"
grep -q '^needed blocks: OK$' "$tmp/out" || fail "M5 Pro fixture: no 'needed blocks: OK'"
[ "$(rc $cli $fx/adt_no_aic.bin)" = 1 ] || fail "adt_no_aic.bin should exit 1"
grep -q '^needed blocks: MISSING aic$' "$tmp/out" || fail "adt_no_aic.bin: aic not named missing"
head -c 100000 "$root/devices/t6050/j716s/adt.bin" > "$tmp/trunc.bin"
[ "$(rc $cli "$tmp/trunc.bin")" = 2 ] || fail "truncated file should exit 2"
[ "$(rc $cli "$tmp/does-not-exist.bin")" = 2 ] || fail "missing file should exit 2"
[ "$(rc $cli)" = 2 ] || fail "no argument should exit 2"

# draft_passes_devgen_check
$cli --draft $fx/adt_unknown_board.bin > "$tmp/draft.toml" || fail "--draft run"
soc=$(sed -n 's/^soc = "\(.*\)"$/\1/p' "$tmp/draft.toml")
[ -n "$soc" ] || fail "draft has no soc line"
mkdir -p "$tmp/devices/$soc"
cp "$tmp/draft.toml" "$tmp/devices/$soc/draft.toml"
[ -f "$root/devices/quirks.toml" ] && cp "$root/devices/quirks.toml" "$tmp/devices/quirks.toml"
python3 -I "$root/tools/devgen/devgen.py" --devices "$tmp/devices" --check >/dev/null || fail "draft rejected by devgen --check"

bash ./check_devanalyze_syms.sh
echo "check_devanalyze: PASS"
