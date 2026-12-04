#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# G4d (OWNER-APPROVAL, end of S2, macOS): remove the G4c1 install, check that the legacy default boots again and that its Apple
# set equals its sealed set (verdict window without the accept), then clear the stale accept value. Needs OB_GATE_ACK=g4d.
# usage: g4d.sh --out DIR --obinstall CMD --legacy-vgid UUID --legacy-seal seal.json --other-mount PATH --other-dev DEV
set -u
here=$(cd "$(dirname "$0")" && pwd)
. "$here/lib.sh"
gate_need_ack g4d
OUT= OBI= VG= SEAL= OM= OD=
while [ $# -gt 0 ]; do
    case $1 in
        --out) OUT=$2 ;; --obinstall) OBI=$2 ;; --legacy-vgid) VG=$2 ;; --legacy-seal) SEAL=$2 ;; --other-mount) OM=$2 ;; --other-dev) OD=$2 ;;
        *) gate_usage "g4d.sh --out DIR --obinstall CMD --legacy-vgid UUID --legacy-seal F --other-mount PATH --other-dev DEV" ;;
    esac
    shift 2 || gate_usage "missing value"
done
[ -n "$OBI" ] && [ -n "$VG" ] && [ -n "$SEAL" ] && [ -n "$OM" ] && [ -n "$OD" ] || gate_usage "all arguments are required"
gate_out "$OUT"
gate_snap before

printf 'remove\n' | $OBI remove --legacy-vgid "$VG" --other-mount "$OM" --other-dev "$OD" > "$GATE_OUT/remove.txt" 2>&1 \
    && gate_pass remove || { gate_fail remove "rc $?"; gate_finish g4d; }
grep -q 'every remaining entry is unchanged' "$GATE_OUT/remove.txt" && gate_pass table-remainder-unchanged || gate_fail table-remainder-unchanged

# the legacy OS is the default again
bless --getBoot > "$GATE_OUT/getboot.txt" 2>&1
grep -q "$OD" "$GATE_OUT/getboot.txt" && gate_pass legacy-is-default "$OD" || gate_fail legacy-is-default "bless --getBoot does not name $OD"

# the legacy slot's Apple set equals its sealed set again: verify's apple-set check passes without the accept value
$OBI verify --seal "$SEAL" > "$GATE_OUT/verify.txt" 2>&1
grep -q '^PASS .*apple-set' "$GATE_OUT/verify.txt" && gate_pass legacy-apple-set-equals-sealed || gate_fail legacy-apple-set-equals-sealed "see verify.txt"

# the accept value of the removed install is stale and harmless; clear it so the next run starts clean
if obnvram clear apple-accept > "$GATE_OUT/clear-accept.txt" 2>&1; then gate_pass accept-cleared; else gate_fail accept-cleared "obnvram rc $?"; fi
gate_snap after
gate_finish g4d
