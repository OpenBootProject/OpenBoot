#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# G4c1 evening part (OWNER-APPROVAL in the journal, then unattended): stub container, ESP, slot, no hand-off; then accept-apple
# for the legacy install. If any step fails: `obinstall remove --stub-only` the same evening. Never runs without OB_GATE_ACK=g4c1-evening.
# usage: g4c1-evening.sh --out DIR --obinstall CMD --legacy-vgid UUID --other-mount PATH --other-dev DEV
# --other-mount/--other-dev name the OS that stays bootable (the legacy group) for the rollback's bless check.
set -u
here=$(cd "$(dirname "$0")" && pwd)
. "$here/lib.sh"
gate_need_ack g4c1-evening
OUT= OBI= VG= OM= OD=
while [ $# -gt 0 ]; do
    case $1 in
        --out) OUT=$2 ;; --obinstall) OBI=$2 ;; --legacy-vgid) VG=$2 ;; --other-mount) OM=$2 ;; --other-dev) OD=$2 ;;
        *) gate_usage "g4c1-evening.sh --out DIR --obinstall CMD --legacy-vgid UUID --other-mount PATH --other-dev DEV" ;;
    esac
    shift 2 || gate_usage "missing value"
done
[ -n "$OBI" ] && [ -n "$VG" ] && [ -n "$OM" ] && [ -n "$OD" ] || gate_usage "all of --obinstall --legacy-vgid --other-mount --other-dev are required"
gate_out "$OUT"
gate_snap before

rollback() {
    gate_say "ROLLBACK: obinstall remove --stub-only"
    printf 'remove\n' | $OBI remove --stub-only --legacy-vgid "$VG" --other-mount "$OM" --other-dev "$OD" > "$GATE_OUT/rollback.txt" 2>&1 \
        && gate_pass rollback-stub-only || gate_fail rollback-stub-only "rc $?; the stub and ESP may still be on the disk: do not continue"
    gate_snap after-rollback
    gate_finish g4c1-evening
}

$OBI install --stub-only --no-log --stop-before-handoff --backup-ack > "$GATE_OUT/install.txt" 2>&1 < /dev/null \
    && gate_pass install-stub-only || { gate_fail install-stub-only "rc $?"; rollback; }
# the prediction after the write must still be window for the new install and window/apple-entries for the others
if grep -q '^prediction: new -> window$' "$GATE_OUT/install.txt"; then gate_pass prediction-new-window; else gate_fail prediction-new-window "no 'prediction: new -> window' line"; rollback; fi
grep '^prediction: ' "$GATE_OUT/install.txt" | grep -v '^prediction: new ' | grep -vq -e '-> window$' -e '-> apple-entries$' \
    && { gate_fail prediction-others "unexpected verdict"; rollback; } || gate_pass prediction-others
# no ob-* variable may have been written by this step (another install is present)
nvram -p > "$GATE_OUT/after-install.nvram.txt" 2>&1
cmp -s "$GATE_OUT/before.nvram.txt" "$GATE_OUT/after-install.nvram.txt" && gate_pass no-nvram-writes || { gate_fail no-nvram-writes "nvram changed"; rollback; }
printf 'accept\n' | $OBI accept-apple --vgid "$VG" > "$GATE_OUT/accept.txt" 2>&1 && gate_pass accept-apple || { gate_fail accept-apple "rc $?"; rollback; }
gate_say "next, by hand: READ-ONLY boot check of the legacy install (window opens, Windows writes). If it fails: obinstall remove --stub-only"
gate_finish g4c1-evening
