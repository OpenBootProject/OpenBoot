#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# G4b pre-flight on the carrier, before the owner takes it to 1TR (read-only): the legacy kit is intact and the rollback objects
# are the ones the checklist names. Prints the md5 table the owner compares in 1TR.
# usage: g4b-preflight.sh --out DIR --kit <carrier>/obinstall --rollback-md5 TAG=MD5 [--rollback-md5 TAG=MD5 ...]
set -u
here=$(cd "$(dirname "$0")" && pwd)
. "$here/lib.sh"
OUT= KIT= RB=
while [ $# -gt 0 ]; do
    case $1 in
        --out) OUT=$2 ;; --kit) KIT=$2 ;; --rollback-md5) RB="$RB $2" ;;
        *) gate_usage "g4b-preflight.sh --out DIR --kit DIR --rollback-md5 TAG=MD5 ..." ;;
    esac
    shift 2 || gate_usage "missing value"
done
[ -n "$KIT" ] && [ -d "$KIT" ] || gate_usage "--kit DIR is required"
[ -n "$RB" ] || gate_usage "at least one --rollback-md5 TAG=MD5 (the rollback objects named on the checklist)"
gate_out "$OUT"
md() { md5 -q "$1" 2>/dev/null || md5sum "$1" | cut -d' ' -f1; }

# every file in MD5SUMS has the recorded md5 and nothing else is in the kit's sum list
while read -r sum name; do
    name=${name#\*}
    [ -f "$KIT/$name" ] || { gate_fail "file:$name" "missing"; continue; }
    got=$(md "$KIT/$name")
    [ "$got" = "$sum" ] && gate_pass "md5:$name" "$got" || gate_fail "md5:$name" "$got, MD5SUMS says $sum"
done < "$KIT/MD5SUMS"

# the object has the package header and a filled slot
magic() { [ "$(dd if="$1" bs=1 skip="$2" count=8 2>/dev/null)" = "$3" ]; }
o=$KIT/openboot-nobx-kc.macho
magic "$o" 41648128 OBFDPKG1 && gate_pass object-package-header || gate_fail object-package-header
magic "$o" $((41648128 + 16384)) OBSLOT01 && gate_pass object-filled-slot || gate_fail object-filled-slot
[ "$(wc -c < "$o" | tr -d ' ')" = 50331648 ] && gate_pass object-size || gate_fail object-size

# the rollback objects are exactly the named ones (by md5), found as rollback-<tag>/
for kv in $RB; do
    tag=${kv%%=*}; want=${kv#*=}
    f=$KIT/rollback-$tag/openboot-nobx-kc.macho
    if [ -f "$f" ] && [ "$(md "$f")" = "$want" ]; then gate_pass "rollback:$tag" "$want"; else gate_fail "rollback:$tag" "not the object the checklist names"; fi
    [ -f "$KIT/rollback-$tag.sh" ] && gate_pass "rollback-script:$tag" || gate_fail "rollback-script:$tag" "missing"
done
[ -f "$KIT/install.sh" ] && grep -q OBSLOT01 "$KIT/install.sh" && gate_pass install-requires-slot || gate_fail install-requires-slot "kit not made with --require-slot"
grep -l '@OB_' "$KIT"/*.sh > /dev/null 2>&1 && gate_fail no-placeholders "placeholder left in a script" || gate_pass no-placeholders
{ echo "md5 table (compare in 1TR with md5 -q):"; cat "$KIT/MD5SUMS"; } | tee "$GATE_OUT/md5-table.txt" > /dev/null
gate_finish g4b-preflight
