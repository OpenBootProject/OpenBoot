#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# Live-adopt session gates (read only). One script, three phases:
#   precheck  in macOS: the read-only checks C2 to C6 of the live-install session plan, by name, and nothing changes
#             (diskutil table and every ob-* variable are byte-identical before and after)
#       C2  the installed object: one coih in the group's policy, its kernelcache.custom.<coih> payload md5 equals the expected one
#       C3  the group is listed, the deleteVolumeGroup verb exists, the crypto users are recorded (never required)
#       C4  the Apple reference layout is recorded (restore tree, bootcaches)
#       C5  boot-volume and upgrade-boot-volume are recorded; `ob-apple-accept` must be absent
#       C6  `obinstall install --adopt <vgid> --dry-run`: the legacy group predicts apple-entries, the new install window,
#           exactly one addPartition line, and the expected partition line
#   s8        the stub's first boot: the console/OBLLLOG text against the seal.json of the stub (id, mode, window line, key-set
#             line, profile, trackpad firmware and Wi-Fi lines), through gatelines.py --gate g4c1
#   rollback  the same for the rolled-back object bound to the stub (gatelines.py --gate rollback: the trackpad firmware may come
#             from the object's embedded copy and there is no Wi-Fi line)
# usage: live-adopt.sh precheck --out DIR --obinstall CMD --vgid UUID --preboot DIR --expect-object-md5 MD5
#                      [--expect-partition-line TEXT] [--adopt-arg ARG ...] [--container DISK --data-slice SLICE] [--system-mount DIR]
#        live-adopt.sh s8|rollback --out DIR --log FILE --seal seal.json
set -u
here=$(cd "$(dirname "$0")" && pwd)
. "$here/lib.sh"
USAGE="live-adopt.sh precheck --out DIR --obinstall CMD --vgid UUID --preboot DIR --expect-object-md5 MD5 [...] | live-adopt.sh s8|rollback --out DIR --log FILE --seal seal.json"
PHASE=${1:-}
[ -n "$PHASE" ] || gate_usage "$USAGE"
shift
OUT='' OBI='' VG='' PRE='' MD5='' PLINE='' ADOPT_ARGS='' CONT='' DSLICE='' SYSM='' LOGF='' SEAL=''
while [ $# -gt 0 ]; do
    case $1 in
        --out) OUT=$2 ;; --obinstall) OBI=$2 ;; --vgid) VG=$2 ;; --preboot) PRE=$2 ;; --expect-object-md5) MD5=$2 ;;
        --expect-partition-line) PLINE=$2 ;; --adopt-arg) ADOPT_ARGS="$ADOPT_ARGS $2" ;;
        --container) CONT=$2 ;; --data-slice) DSLICE=$2 ;; --system-mount) SYSM=$2 ;;
        --log) LOGF=$2 ;; --seal) SEAL=$2 ;;
        *) gate_usage "$USAGE" ;;
    esac
    shift 2 || gate_usage "missing value"
done
refuse() { echo "REFUSED: $*" >&2; exit 2; }

case $PHASE in
precheck)
    [ -n "$OBI" ] && [ -n "$VG" ] && [ -n "$PRE" ] && [ -n "$MD5" ] || gate_usage "$USAGE"
    case $VG in *[!0-9A-Fa-f-]*) refuse "--vgid is not a UUID" ;; esac
    case $MD5 in *[!0-9a-f]*) refuse "--expect-object-md5 is lower-case hex" ;; esac
    [ ${#MD5} = 32 ] || refuse "--expect-object-md5 is 32 hex characters"
    for a in $ADOPT_ARGS; do case $a in *[!0-9A-Za-z/._=:-]*) refuse "bad --adopt-arg" ;; esac; done
    NVG=$(sed -n 's/^guid[[:space:]]\{1,\}//p' "$here/../src/nvvars.txt")
    [ -n "$NVG" ] || refuse "no GUID in src/nvvars.txt"
    gate_out "$OUT"
    gate_snap before

    # C2: the installed object, found by the coih of the policy (never "the only kernelcache.custom.*")
    bputil -d -v "$VG" < /dev/null > "$GATE_OUT/c2-bputil.txt" 2>&1 || gate_fail C2-bputil "bputil -d -v failed"
    coih=$(sed -n 's/.*(coih):[[:space:]]*\([0-9A-Fa-f]\{1,\}\)[[:space:]]*$/\1/p' "$GATE_OUT/c2-bputil.txt" | tr 'a-f' 'A-F')
    if [ -n "$coih" ] && [ "$(echo "$coih" | wc -l | tr -d ' ')" = 1 ]; then
        gate_pass C2-coih "$coih"
        n=0 obj=''
        for f in "$PRE"/boot/*/System/Library/Caches/com.apple.kernelcaches/kernelcache.custom."$coih"; do [ -f "$f" ] && { n=$((n + 1)); obj=$f; }; done
        if [ $n = 1 ]; then
            got=$(python3 -I -c 'import hashlib, sys
sys.path.insert(0, sys.argv[1])
import im4p
d = open(sys.argv[2], "rb").read()
print(hashlib.md5(im4p.payload(d) if im4p.is_der(d) else d).hexdigest())' "$here/../src" "$obj") || got=
            echo "payload md5 $got" > "$GATE_OUT/c2-object.txt"
            [ "$got" = "$MD5" ] && gate_pass C2-object-md5 "$got" || gate_fail C2-object-md5 "payload md5 '$got', expected $MD5"
        else
            gate_fail C2-object-by-coih "$n files for coih $coih under $PRE"
        fi
    else
        gate_fail C2-coih "no single coih line in the policy of $VG"
    fi

    # C3: group ids, verbs, credential (the credential is recorded, never required)
    diskutil apfs listVolumeGroups ${CONT:+"$CONT"} -plist > "$GATE_OUT/c3-groups.plist" 2>&1
    grep -qi "$VG" "$GATE_OUT/c3-groups.plist" && gate_pass C3-group-listed "$VG" || gate_fail C3-group-listed "group $VG not in listVolumeGroups"
    diskutil apfs 2>&1 | grep -iE 'deleteVolumeGroup|deleteVolume' > "$GATE_OUT/c3-verbs.txt"
    grep -qi deleteVolumeGroup "$GATE_OUT/c3-verbs.txt" && gate_pass C3-verb-deleteVolumeGroup || gate_fail C3-verb-deleteVolumeGroup "verb not offered"
    if [ -n "$DSLICE" ]; then
        diskutil apfs listCryptoUsers "$DSLICE" > "$GATE_OUT/c3-crypto-users.txt" 2>&1
        gate_say "C3 crypto users recorded in c3-crypto-users.txt; ask the owner about the old account password or recovery key"
    else
        gate_say "C3 crypto users: skipped (no --data-slice)"
    fi

    # C4: the Apple reference layout, recorded for the stub builder
    ls "$PRE/restore" 2>&1 | head -40 > "$GATE_OUT/c4-restore.txt"
    [ -s "$GATE_OUT/c4-restore.txt" ] && gate_pass C4-restore-tree-recorded || gate_fail C4-restore-tree-recorded "empty or missing $PRE/restore"
    if [ -n "$SYSM" ]; then
        plutil -p "$SYSM/usr/standalone/bootcaches.plist" > "$GATE_OUT/c4-bootcaches.txt" 2>&1 && gate_pass C4-bootcaches-recorded || gate_fail C4-bootcaches-recorded "plutil failed"
    else
        gate_say "C4 bootcaches: skipped (no --system-mount)"
    fi

    # C5: NVRAM is recorded; no accept value is stored yet
    nvram -p 2>&1 | grep -E '^(boot-volume|upgrade-boot-volume)' > "$GATE_OUT/c5-boot-volume.txt"
    [ -s "$GATE_OUT/c5-boot-volume.txt" ] && gate_pass C5-boot-volume-recorded || gate_fail C5-boot-volume-recorded "no boot-volume line"
    for v in ob-default ob-autoboot; do nvram "$NVG:$v" > "$GATE_OUT/c5-$v.txt" 2>&1; done
    if nvram "$NVG:ob-apple-accept" > "$GATE_OUT/c5-ob-apple-accept.txt" 2>&1; then
        gate_fail C5-no-accept "ob-apple-accept is already stored: $(cat "$GATE_OUT/c5-ob-apple-accept.txt")"
    else
        gate_pass C5-no-accept
    fi

    # C6: the rehearsal. Nothing is written; the table must be the one before.
    # shellcheck disable=SC2086
    $OBI install --adopt "$VG" --dry-run $ADOPT_ARGS > "$GATE_OUT/c6-dryrun.txt" 2>&1 && gate_pass C6-dryrun || gate_fail C6-dryrun "rc $?"
    grep -qx "prediction: $VG -> apple-entries" "$GATE_OUT/c6-dryrun.txt" && gate_pass C6-legacy-apple-entries || gate_fail C6-legacy-apple-entries "no 'prediction: $VG -> apple-entries' line"
    grep -qx "prediction: new -> window" "$GATE_OUT/c6-dryrun.txt" && gate_pass C6-new-window || gate_fail C6-new-window "no 'prediction: new -> window' line"
    grep '^prediction: ' "$GATE_OUT/c6-dryrun.txt" | grep -v "^prediction: $VG " | grep -vx 'prediction: new -> window' > "$GATE_OUT/c6-other.txt"
    [ -s "$GATE_OUT/c6-other.txt" ] && gate_fail C6-no-other-predictions "$(cat "$GATE_OUT/c6-other.txt")" || gate_pass C6-no-other-predictions
    np=$(grep -c 'addPartition' "$GATE_OUT/c6-dryrun.txt")
    [ "$np" = 1 ] && gate_pass C6-one-addPartition || gate_fail C6-one-addPartition "$np addPartition lines"
    if [ -n "$PLINE" ]; then
        grep -qF -- "$PLINE" "$GATE_OUT/c6-dryrun.txt" && gate_pass C6-partition-line || gate_fail C6-partition-line "no line with '$PLINE'"
    fi

    gate_snap after
    gate_same "$GATE_OUT/before.diskutil.plist" "$GATE_OUT/after.diskutil.plist" && gate_pass diskutil-unchanged || gate_fail diskutil-unchanged
    gate_same "$GATE_OUT/before.nvram.txt" "$GATE_OUT/after.nvram.txt" && gate_pass nvram-unchanged || gate_fail nvram-unchanged
    gate_finish live-adopt-precheck
    ;;
s8|rollback)
    [ -n "$LOGF" ] && [ -f "$LOGF" ] && [ -n "$SEAL" ] && [ -f "$SEAL" ] || gate_usage "$USAGE"
    gate_out "$OUT"
    # the seal's fields, one per file (the window line has spaces)
    python3 -I -c 'import json, sys
s = json.load(open(sys.argv[1]))
for k in ("install_id8", "mode", "window_line", "keyset_line"):
    v = s.get(k)
    open(sys.argv[2] + "/seal." + k, "w").write("" if v is None else str(v))' "$SEAL" "$GATE_OUT" 2>"$GATE_OUT/seal-read.err" || refuse "unusable seal $SEAL"
    ID8=$(cat "$GATE_OUT/seal.install_id8"); MODE=$(cat "$GATE_OUT/seal.mode"); WIN=$(cat "$GATE_OUT/seal.window_line"); KEYSET=$(cat "$GATE_OUT/seal.keyset_line")
    [ -n "$ID8" ] && [ -n "$MODE" ] && [ -n "$WIN" ] || refuse "seal lacks install_id8, mode or window_line"
    if [ "$PHASE" = s8 ]; then
        python3 -I "$here/../src/gatelines.py" --gate g4c1 --log "$LOGF" --install-id8 "$ID8" --mode "$MODE" --window-line "$WIN" > "$GATE_OUT/gatelines.txt" 2>&1
        rc=$?
        # profile and key-set lines are printed before the slot line; they are searched in the whole log
        grep -qF 'profile=release lab-hold=1' "$LOGF" && gate_pass profile-line || gate_fail profile-line "no 'profile=release lab-hold=1' line"
        if [ -n "$KEYSET" ]; then
            grep -qF -- "$KEYSET" "$LOGF" && gate_pass keyset-line || gate_fail keyset-line "no '$KEYSET' line"
        else
            gate_fail keyset-line "the seal has no key-set line"
        fi
        gate=live-adopt-s8
    else
        python3 -I "$here/../src/gatelines.py" --gate rollback --log "$LOGF" --install-id8 "$ID8" --mode "$MODE" --window-line "$WIN" > "$GATE_OUT/gatelines.txt" 2>&1
        rc=$?
        gate=live-adopt-rollback
    fi
    case $rc in 0) gate_pass gatelines ;; *) gate_fail gatelines "rc $rc: $(grep -E '^(FAIL|REFUSED)' "$GATE_OUT/gatelines.txt" | tr '\n' ';')" ;; esac
    gate_finish "$gate"
    ;;
*) gate_usage "$USAGE" ;;
esac
