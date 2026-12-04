#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# C9, the accept rehearsal (WRITES, reversibly), run in macOS as root on the M5. The rehearsal adds a 1 MiB Microsoft Basic Data partition in the
# gap the stub will use, stores `ob-apple-accept` for the installed object, lets the owner's hold checks see `accept: offer` and
# `accept: accepted`, then removes the partition again and deletes the accept. Phases, in this order only:
#           (Basic Data, not the APFS type: macOS cannot remove a bare APFS-typed partition, see docs-src/testing/installer-gates.md)
#   add     record the raw GPT head/tail md5 (must equal the baseline), check the anchor, the gap and diskutil's placement
#           (partition.expected_range / check_placement) BEFORE, `diskutil addPartition`, check AFTER (every baseline entry
#           byte-identical by GUID, exactly one new entry at the expected range)
#   accept  resolve the installed object by its coih (bputil -d -v <vgid>), run `obinstall accept-apple` on that explicit path,
#           read the stored value back by name
#   undo    `diskutil eraseVolume free free` on the slice resolved by the new partition's GUID, GPT md5 equal to the baseline
#           (a difference FAILS loudly), table equal to the baseline; ONLY THEN `nvram -d` of the accept and a read back. When the
#           erase or any check fails the accept stays (Windows keeps booting) and a RECOVERY line says what to do; undo may be re-run
#   check   (read only, any time after add) expected hold lines from a file against a hold log
# The anchor, the gap and the baseline are arguments, never constants: the script refuses when the disk differs from them.
# usage: c9-accept.sh PHASE --state DIR --disk DISK --anchor-slice DEV --anchor-guid GUID --gap-first N --gap-last N
#                     --expect-range FIRST-LAST --baseline-head-md5 MD5 --baseline-tail-md5 MD5 [--size-bytes N]
#   accept also: --obinstall CMD --vgid UUID --preboot DIR [--install-id-prefix HEX]    (typed word `accept` on stdin)
#   check  also: --hold-log FILE --expect-file FILE   (one fixed string per line, `!string` = must be absent, # comments)
# Writing phases need OB_GATE_ACK=C9, exported only after the owner's approval is in the journal.
set -u
here=$(cd "$(dirname "$0")" && pwd)
. "$here/lib.sh"
USAGE="c9-accept.sh add|accept|undo|check --state DIR --disk DISK --anchor-slice DEV --anchor-guid GUID --gap-first N --gap-last N --expect-range F-L --baseline-head-md5 MD5 --baseline-tail-md5 MD5 [...]"
PHASE=${1:-}
[ -n "$PHASE" ] || gate_usage "$USAGE"
shift
STATE= DISK= ASLICE= AGUID= GF= GL= EXP= HMD= TMD= SIZE=1048576 OBI= VG= PRE= IDP= HOLD= EXPF=
while [ $# -gt 0 ]; do
    case $1 in
        --state) STATE=$2 ;; --disk) DISK=$2 ;; --anchor-slice) ASLICE=$2 ;; --anchor-guid) AGUID=$2 ;;
        --gap-first) GF=$2 ;; --gap-last) GL=$2 ;; --expect-range) EXP=$2 ;;
        --baseline-head-md5) HMD=$2 ;; --baseline-tail-md5) TMD=$2 ;; --size-bytes) SIZE=$2 ;;
        --obinstall) OBI=$2 ;; --vgid) VG=$2 ;; --preboot) PRE=$2 ;; --install-id-prefix) IDP=$2 ;;
        --hold-log) HOLD=$2 ;; --expect-file) EXPF=$2 ;;
        *) gate_usage "$USAGE" ;;
    esac
    shift 2 || gate_usage "missing value"
done
refuse() { echo "REFUSED: $*" >&2; exit 2; }
case $PHASE in add|accept|undo|check) ;; *) gate_usage "$USAGE" ;; esac
[ -n "$STATE" ] || gate_usage "--state DIR is required"
NVG=$(sed -n 's/^guid[[:space:]]\{1,\}//p' "$here/../src/nvvars.txt")
[ -n "$NVG" ] || refuse "no GUID in src/nvvars.txt"
NVKEY=$NVG:ob-apple-accept
BASIC_T=EBD0A0A2-B9E5-4433-87C0-68B6B72699C7
helper() { python3 -I "$here/../src/c9gate.py" "$@"; }

if [ "$PHASE" != check ]; then
    [ -n "$DISK" ] && [ -n "$ASLICE" ] && [ -n "$AGUID" ] && [ -n "$GF" ] && [ -n "$GL" ] && [ -n "$EXP" ] && [ -n "$HMD" ] && [ -n "$TMD" ] \
        || gate_usage "$USAGE"
    case $DISK in disk[0-9]) ;; *) refuse "--disk is not a whole disk name" ;; esac
    case $ASLICE in disk[0-9]s[0-9]*) ;; *) refuse "--anchor-slice is not a slice name" ;; esac
    case $AGUID in *[!0-9A-Fa-f-]*) refuse "--anchor-guid is not a GUID" ;; esac
    case "$GF$GL$SIZE" in ''|*[!0-9]*) refuse "--gap-first, --gap-last and --size-bytes are decimal numbers" ;; esac
    case $EXP in [0-9]*-[0-9]*) ;; *) refuse "--expect-range is FIRST-LAST" ;; esac
    case $EXP in *[!0-9-]*) refuse "--expect-range is FIRST-LAST" ;; esac
    case $HMD$TMD in *[!0-9a-f]*) refuse "baseline md5 values are lower-case hex" ;; esac
    [ ${#HMD} = 32 ] && [ ${#TMD} = 32 ] || refuse "baseline md5 values are 32 hex characters"
    [ "$DISK" = "${ASLICE%s*}" ] || refuse "--anchor-slice $ASLICE is not on $DISK"
fi

# --- phase order: the state directory is the only memory between the phases
done_has() { [ -f "$STATE/phases" ] && grep -qx "$1" "$STATE/phases"; }
mark() { echo "$1" >> "$STATE/phases"; }
case $PHASE in
    add)
        if [ -e "$STATE" ] && [ -n "$(ls -A "$STATE" 2>/dev/null)" ]; then refuse "$STATE exists and is not empty: add runs once per rehearsal"; fi
        ;;
    accept) done_has add || refuse "accept before add"; done_has accept && refuse "accept already ran"; done_has undo && refuse "accept after undo" ;;
    undo) done_has add || refuse "undo before add"; done_has undo && refuse "undo already ran" ;;
    check) done_has add || refuse "check before add" ;;
esac
[ "$PHASE" = check ] || gate_need_ack C9
mkdir -p "$STATE" || exit 2
# check may run after every hold: each run gets its own report directory
SUF=
if [ "$PHASE" = check ]; then k=1; while [ -e "$STATE/out-check-$k" ]; do k=$((k + 1)); done; SUF=-$k; fi
# a failed undo may be re-run: its later reports get their own directory
if [ "$PHASE" = undo ] && [ -e "$STATE/out-undo" ]; then k=2; while [ -e "$STATE/out-undo-$k" ]; do k=$((k + 1)); done; SUF=-$k; fi
gate_out "$STATE/out-$PHASE$SUF"

# dump <tag>: raw GPT of the disk into the out dir; sets HM TM (head/tail md5)
dump() {
    gate_gpt_dump "$DISK" "$GATE_OUT/$1" || { gate_fail "dump:$1" "raw GPT read failed"; gate_finish "C9-$PHASE"; }
    HM=$(gate_md5 "$GATE_OUT/$1.head"); TM=$(gate_md5 "$GATE_OUT/$1.tail")
    echo "gpt $1: head md5 $HM, tail md5 $TM" >> "$GATE_OUT/md5.txt"
}
die() { gate_fail "$1" "$2"; gate_finish "C9-$PHASE"; }
nv_value() { # prints the value; rc 1 when absent
    _o=$(nvram "$NVKEY" 2>&1) || return 1
    echo "$_o" | sed 's/^[^	]*	//'
}

case $PHASE in
add)
    dump before
    [ "$HM" = "$HMD" ] && [ "$TM" = "$TMD" ] && gate_pass gpt-baseline "head $HM tail $TM" || die gpt-baseline "head $HM tail $TM, expected $HMD $TMD: not the known state, nothing written"
    cur=$(helper slice "$AGUID") || die anchor-slice "anchor GUID not found: $cur"
    [ "$cur" = "$ASLICE" ] && gate_pass anchor-slice "$cur" || die anchor-slice "GUID is on $cur, given $ASLICE: nothing written"
    # Basic Data starts rounded up and ends rounded down to 1 MiB inside [gap start, gap start + n): the bytes sent cover the
    # skipped part too (FACTS.md fact 2), so the partition has exactly --size-bytes whatever the alignment of the gap
    bs=$(helper geom "$GATE_OUT/before.info.plist" | cut -d' ' -f1)
    case $bs in ''|*[!0-9]*) die block-size "no block size in the disk info" ;; esac
    SENT=$(( (${EXP#*-} + 1 - GF) * bs ))
    [ $(( (${EXP#*-} - ${EXP%-*} + 1) * bs )) = "$SIZE" ] || die placement-size "--expect-range $EXP is not --size-bytes $SIZE: nothing written"
    r=$(helper before "$GATE_OUT/before.info.plist" "$GATE_OUT/before.head" "$GATE_OUT/before.tail" "$STATE/baseline-entries.txt" \
        --anchor-guid "$AGUID" --gap-first "$GF" --gap-last "$GL" --expect "$EXP" --bytes "$SENT") && gate_pass placement-before "$r" \
        || die placement-before "$r: nothing written"
    { echo "$HMD"; echo "$TMD"; } > "$STATE/baseline.md5"
    mark add
    diskutil addPartition "$ASLICE" "%$BASIC_T%" '%noformat%' "${SENT}B" > "$GATE_OUT/addpartition.txt" 2>&1 \
        && gate_pass addpartition || gate_fail addpartition "rc $?: run undo, then check the table"
    dump after
    r=$(helper after "$GATE_OUT/after.info.plist" "$GATE_OUT/after.head" "$GATE_OUT/after.tail" "$STATE/baseline-entries.txt" --expect "$EXP" --bytes "$SIZE") \
        && { echo "$r" > "$STATE/new-guid"; gate_pass placement-after "new partition $r"; } || gate_fail placement-after "$r: run undo, then check the table"
    ;;
accept)
    [ -n "$OBI" ] && [ -n "$VG" ] && [ -n "$PRE" ] || gate_usage "$USAGE"
    case $VG in *[!0-9A-Fa-f-]*) refuse "--vgid is not a UUID" ;; esac
    [ -d "$PRE" ] || refuse "--preboot is not a directory"
    case $IDP in *[!0-9A-Fa-f]*) refuse "--install-id-prefix is hex" ;; esac
    IDP=$(printf '%s' "$IDP" | tr 'a-f' 'A-F') # the stored value is upper-case hex
    dump now
    r=$(helper after "$GATE_OUT/now.info.plist" "$GATE_OUT/now.head" "$GATE_OUT/now.tail" "$STATE/baseline-entries.txt" --expect "$EXP" --bytes "$SIZE") \
        && gate_pass gpt-has-rehearsal-partition "$r" || die gpt-has-rehearsal-partition "$r"
    nv_value > /dev/null && die accept-absent-before "$NVKEY is already set: not a clean rehearsal"
    gate_pass accept-absent-before
    bputil -d -v "$VG" < /dev/null > "$GATE_OUT/bputil.txt" 2>&1 || die bputil "bputil -d -v failed"
    coih=$(sed -n 's/.*(coih):[[:space:]]*\([0-9A-Fa-f]\{1,\}\)[[:space:]]*$/\1/p' "$GATE_OUT/bputil.txt" | tr 'a-f' 'A-F')
    [ -n "$coih" ] && [ "$(echo "$coih" | wc -l | tr -d ' ')" = 1 ] || die coih "no single coih line in the policy of $VG"
    n=0; obj=
    for f in "$PRE"/boot/*/System/Library/Caches/com.apple.kernelcaches/kernelcache.custom."$coih"; do
        [ -f "$f" ] && { n=$((n + 1)); obj=$f; }
    done
    [ $n = 1 ] && gate_pass object-by-coih "$obj" || die object-by-coih "$n files for coih $coih under $PRE"
    echo "object md5 $(gate_md5 "$obj")" >> "$GATE_OUT/md5.txt"
    mark accept
    $OBI accept-apple --vgid "$VG" --object "$obj" > "$GATE_OUT/accept.txt" 2>&1 && gate_pass accept-apple || gate_fail accept-apple "rc $?"
    cat "$GATE_OUT/accept.txt"
    val=$(nv_value) || val=
    case $val in
        4F4241434331"$IDP"*) [ ${#val} = 108 ] && echo "$val" | grep -q '^[0-9A-F]*$' && gate_pass accept-read-back "108 hex characters, OBACC1" \
            || gate_fail accept-read-back "malformed value" ;;
        *) gate_fail accept-read-back "not an OBACC1 value${IDP:+ for id prefix $IDP}" ;;
    esac
    ;;
undo)
    [ -f "$STATE/new-guid" ] || die new-guid "no new partition GUID recorded: inspect the table by hand, nothing erased"
    ng=$(cat "$STATE/new-guid")
    [ "$(sed -n 1p "$STATE/baseline.md5")" = "$HMD" ] && [ "$(sed -n 2p "$STATE/baseline.md5")" = "$TMD" ] \
        || die baseline-args "the baseline md5 values differ from those recorded by add"
    dump now
    r=$(helper after "$GATE_OUT/now.info.plist" "$GATE_OUT/now.head" "$GATE_OUT/now.tail" "$STATE/baseline-entries.txt" --expect "$EXP" --bytes "$SIZE") \
        && gate_pass gpt-has-rehearsal-partition "$r" || die gpt-has-rehearsal-partition "$r: nothing erased"
    [ "$r" = "$ng" ] || die rehearsal-guid "the new entry is $r, add recorded $ng: nothing erased"
    sl=$(helper slice "$ng" --size "$SIZE") && gate_pass resolve-slice "$ng -> $sl" || die resolve-slice "$sl: nothing erased"
    # order matters: erase, verify the GPT, and only then delete the accept. A failed erase leaves the accept in place, so the
    # machine still boots Windows (the Apple set has changed and the accept is what lets it through).
    RECOV="RECOVERY: the accept $NVKEY is KEPT and the rehearsal partition may still exist. Check the table with \`diskutil list $DISK\`; remove the partition with \`diskutil eraseVolume free free $sl\` (re-check the slice by GUID $ng first), compare the raw GPT md5 with the baseline, and only then run \`nvram -d $NVKEY\`. Re-running undo is allowed while the partition exists."
    if ! diskutil eraseVolume free free "$sl" > "$GATE_OUT/erase.txt" 2>&1; then
        gate_fail erase-free "rc $?: $RECOV"
        gate_finish "C9-$PHASE"
    fi
    gate_pass erase-free "$sl"
    dump restored
    if [ "$HM" = "$HMD" ] && [ "$TM" = "$TMD" ]; then gate_pass gpt-md5-baseline "head $HM tail $TM"
    else gate_fail gpt-md5-baseline "GPT DIFFERS FROM THE BASELINE: head $HM tail $TM, expected $HMD $TMD"; fi
    r=$(helper restored "$GATE_OUT/restored.info.plist" "$GATE_OUT/restored.head" "$GATE_OUT/restored.tail" "$STATE/baseline-entries.txt") \
        && gate_pass table-restored "$r" || gate_fail table-restored "$r"
    if [ "$GATE_FAILS" != 0 ]; then
        gate_fail accept-kept "the GPT is not verified, so the accept is not deleted. $RECOV"
        gate_finish "C9-$PHASE"
    fi
    nvram -d "$NVKEY" > "$GATE_OUT/nvram-delete.txt" 2>&1
    if nv_value > /dev/null; then gate_fail accept-deleted "$NVKEY is still set: delete it by hand with \`nvram -d $NVKEY\`"; else gate_pass accept-deleted; fi
    [ "$GATE_FAILS" = 0 ] && mark undo
    ;;
check)
    [ -f "$HOLD" ] && [ -f "$EXPF" ] || gate_usage "$USAGE"
    n=0
    while IFS= read -r l || [ -n "$l" ]; do
        case $l in ''|'#'*) continue ;; esac
        n=$((n + 1))
        case $l in
            '!'*) s=${l#!}; if grep -qF -- "$s" "$HOLD"; then gate_fail "hold-absent:$s" "found in $HOLD"; else gate_pass "hold-absent:$s"; fi ;;
            *) if grep -qF -- "$l" "$HOLD"; then gate_pass "hold-line:$l"; else gate_fail "hold-line:$l" "not in $HOLD"; fi ;;
        esac
    done < "$EXPF"
    [ $n -gt 0 ] || gate_fail expect-file "no expected line in $EXPF"
    ;;
esac
gate_finish "C9-$PHASE"
