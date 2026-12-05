#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# G4a (READ-ONLY, night-eligible): on the M5's macOS. Dry-run installs, the prediction table, an optional raw GPT comparison and
# OBLLLOG raw read. `diskutil list -plist` and `nvram -p` and every known ob-* variable (by name) must be byte-identical before and after. Writes only inside --out.
# usage: g4a.sh --out DIR --obinstall CMD --legacy-vgid UUID [--bootstrap SCRIPT] [--gpt-file F --expect-gpt F]
#                [--log-dev DEV --log-lba N --log-count N]
# CMD is the obinstall entry (the runtime of the release under test). --bootstrap is a bootstrap.sh built against a local
# HTTP directory with a throwaway root key. The backup/GPT comparison needs the backup subcommand of Task 4.3: pass --gpt-file
# (the raw GPT the backup wrote) and --expect-gpt (the fixture) to compare them; without them that item is reported as skipped.
set -u
here=$(cd "$(dirname "$0")" && pwd)
. "$here/lib.sh"
OUT= OBI= VG= BOOT= GPT= EXPECT= LDEV= LLBA= LCNT=
while [ $# -gt 0 ]; do
    case $1 in
        --out) OUT=$2 ;; --obinstall) OBI=$2 ;; --legacy-vgid) VG=$2 ;; --bootstrap) BOOT=$2 ;;
        --gpt-file) GPT=$2 ;; --expect-gpt) EXPECT=$2 ;; --log-dev) LDEV=$2 ;; --log-lba) LLBA=$2 ;; --log-count) LCNT=$2 ;;
        *) gate_usage "g4a.sh --out DIR --obinstall CMD --legacy-vgid UUID [...]" ;;
    esac
    shift 2 || gate_usage "missing value"
done
[ -n "$OBI" ] && [ -n "$VG" ] || gate_usage "g4a.sh --out DIR --obinstall CMD --legacy-vgid UUID [...]"
case $VG in *[!0-9A-Fa-f-]*) echo "REFUSED: --legacy-vgid is not a UUID" >&2; exit 2 ;; esac
gate_out "$OUT"

gate_snap before

if [ -n "$BOOT" ]; then
    sh "$BOOT" > "$GATE_OUT/bootstrap.txt" 2>&1 && gate_pass bootstrap || gate_fail bootstrap "rc $?"
else
    gate_say "bootstrap: skipped (no --bootstrap)"
fi

$OBI install --dry-run --legacy-vgid "$VG" > "$GATE_OUT/dryrun-legacy.txt" 2>&1 && gate_pass dryrun-legacy || gate_fail dryrun-legacy "rc $?"
$OBI install --dry-run --stub-only > "$GATE_OUT/dryrun-stub.txt" 2>&1 && gate_pass dryrun-stub || gate_fail dryrun-stub "rc $?"

# prediction table: the new install must predict `window`; every other install `window` or `apple-entries`
n=0
for f in dryrun-legacy.txt dryrun-stub.txt; do
    while IFS= read -r l; do
        case $l in "prediction: "*) ;; *) continue ;; esac
        n=$((n + 1))
        name=$(echo "$l" | sed 's/^prediction: \(.*\) -> .*/\1/')
        v=$(echo "$l" | sed 's/.* -> //')
        if [ "$name" = new ]; then ok=$([ "$v" = window ] && echo 1 || echo 0)
        else case $v in window|apple-entries) ok=1 ;; *) ok=0 ;; esac; fi
        [ "$ok" = 1 ] && gate_pass "prediction:$name" "$v" || gate_fail "prediction:$name" "$v"
    done < "$GATE_OUT/$f"
done
[ $n -gt 0 ] || gate_fail prediction "no prediction line in the dry runs"

if [ -n "$GPT" ] && [ -n "$EXPECT" ]; then
    gate_same "$GPT" "$EXPECT" && gate_pass gpt-raw-equals-fixture || gate_fail gpt-raw-equals-fixture "differs"
else
    gate_say "gpt comparison: skipped"
fi

if [ -n "$LDEV" ]; then
    case "$LLBA$LCNT" in ''|*[!0-9]*) echo "REFUSED: --log-lba and --log-count are decimal numbers" >&2; exit 2 ;; esac
    case "$LDEV" in *[!0-9A-Za-z/._-]*) echo "REFUSED: bad --log-dev" >&2; exit 2 ;; esac
    dd if="$LDEV" bs=4096 skip="$LLBA" count="$LCNT" of="$GATE_OUT/obllog.raw" 2>/dev/null \
        && grep -a -q 'obslot:' "$GATE_OUT/obllog.raw" && gate_pass obllog-raw-read || gate_fail obllog-raw-read "no obslot line"
fi

gate_snap after
gate_same "$GATE_OUT/before.diskutil.plist" "$GATE_OUT/after.diskutil.plist" && gate_pass diskutil-unchanged || gate_fail diskutil-unchanged
gate_same "$GATE_OUT/before.nvram.txt" "$GATE_OUT/after.nvram.txt" && gate_pass nvram-unchanged || gate_fail nvram-unchanged
gate_finish g4a
