#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# gates/live-adopt.sh (precheck, s8, rollback) against fakes and captured texts: no real tool is reached. Synthetic ids only.
set -u
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
G=$ROOT/tools/obinstall/gates
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
fail=0
ok() { echo "ok $1"; }
bad() { echo "FAIL $1${2:+ ($2)}"; fail=1; }
chk() { if [ "$2" = "$3" ]; then ok "$1"; else bad "$1" "rc $3, want $2"; fi; }
has() { grep -q -- "$2" "$3" 2>/dev/null && ok "$1" || bad "$1" "no '$2' in $3"; }

mkdir -p "$T/bin"
for t in sh bash cat grep sed tr cut awk wc dirname head ls dd mkdir cmp tee rm md5sum python3 uname; do ln -s "$(command -v "$t")" "$T/bin/$t"; done
printf '#!/bin/sh\n[ "$1" = "-q" ] && shift\nexec md5sum "$1" | cut -d" " -f1\n' > "$T/bin/md5"
cat > "$T/bin/diskutil" <<'X'
#!/bin/sh
echo "diskutil $*" >> "$LOG"
case "$*" in
  "apfs listVolumeGroups"*) [ -n "${NO_GROUP:-}" ] && echo "<plist/>" || echo "<plist>$VGID</plist>" ;;
  "apfs listCryptoUsers"*) echo "crypto users" ;;
  "apfs") echo "   deleteVolume"; [ -n "${NO_VERB:-}" ] || echo "   deleteVolumeGroup" ;;
  *) echo "<plist>disk ${DISK_STATE:-a}</plist>" ;;
esac
X
cat > "$T/bin/bputil" <<'X'
#!/bin/sh
echo "bputil $*" >> "$LOG"
echo "Local policy:"
[ -n "${NO_COIH:-}" ] || echo "        Custom Object Identifier Hash (coih):  ${COIH:-AABBCC01}"
X
cat > "$T/bin/plutil" <<'X'
#!/bin/sh
echo "plutil $*" >> "$LOG"; echo "bootcaches"
X
cat > "$T/bin/nvram" <<'X'
#!/bin/sh
echo "nvram $*" >> "$LOG"
case "$1" in
  -p) echo "boot-volume	AAAA:BBBB:CCCC"; echo "upgrade-boot-volume	AAAA:BBBB:CCCC" ;;
  *:ob-apple-accept) [ -n "${HAVE_ACCEPT:-}" ] && { echo "ob-apple-accept	00"; exit 0; }; echo "nvram: Error getting variable" >&2; exit 1 ;;
  *:ob-*) echo "nvram: Error getting variable" >&2; exit 1 ;;
esac
X
cat > "$T/obinstall" <<'X'
#!/bin/sh
echo "obinstall $*" >> "$LOG"
[ "$1" = install ] || exit 0
echo "prediction: $VGID -> ${LEGACY_VERDICT:-apple-entries}"
echo "prediction: new -> ${NEW_VERDICT:-window}"
[ -n "${EXTRA_PRED:-}" ] && echo "prediction: other -> wrong-window"
echo "diskutil addPartition disk0s6 APFS OpenBoot 1000B"
[ -n "${TWO_ADD:-}" ] && echo "diskutil addPartition disk0s7 APFS OpenBoot 1000B"
exit ${DRY_RC:-0}
X
chmod +x "$T/bin/md5" "$T/bin/diskutil" "$T/bin/bputil" "$T/bin/plutil" "$T/bin/nvram" "$T/obinstall"
export LOG=$T/log
VG=11111111-2222-3333-4444-555555555555
PRE=$T/preboot
mkdir -p "$PRE/boot/x/System/Library/Caches/com.apple.kernelcaches" "$PRE/restore"
echo f > "$PRE/restore/BuildManifest.plist"
printf 'synthetic object' > "$PRE/boot/x/System/Library/Caches/com.apple.kernelcaches/kernelcache.custom.AABBCC01"
OMD=$(md5sum "$PRE/boot/x/System/Library/Caches/com.apple.kernelcaches/kernelcache.custom.AABBCC01" | cut -d' ' -f1)

n=0
r() { n=$((n + 1)); O=$T/o$n; : > "$LOG"; env -i PATH="$T/bin" LOG="$LOG" VGID="$VG" "$@" "$T/bin/sh" "$G/live-adopt.sh" "${ARGS[@]}" --out "$O" > "$T/out" 2>&1; }
PRE_ARGS=(precheck --obinstall "$T/obinstall" --vgid "$VG" --preboot "$PRE" --expect-object-md5 "$OMD" --expect-partition-line "addPartition disk0s6")

ARGS=("${PRE_ARGS[@]}"); r; chk precheck_pass 0 $?
has precheck_report "GATE live-adopt-precheck: PASS" "$O/report.txt"
has precheck_named_c2 "PASS C2-object-md5" "$O/report.txt"
has precheck_dryrun_adopt "obinstall install --adopt $VG --dry-run" "$LOG"
grep -E '^(diskutil|nvram|obinstall|bputil|plutil)' "$LOG" | grep -Ev '^(diskutil (list -plist|apfs listVolumeGroups.*|apfs|apfs listCryptoUsers .*)|nvram -p|nvram [0-9A-F-]+:ob-[a-z-]+|bputil -d -v [0-9A-F-]+|obinstall install --adopt [0-9A-F-]+ --dry-run.*|plutil -p .*)$' > "$T/viol" \
    && bad precheck_only_read_only_commands "$(cat "$T/viol")" || ok precheck_only_read_only_commands
ARGS=("${PRE_ARGS[@]}" --container disk3 --data-slice disk3s7 --system-mount "$T"); r; chk precheck_optional_records 0 $?
has precheck_crypto_recorded "crypto users" "$O/c3-crypto-users.txt"
ARGS=("${PRE_ARGS[@]}"); r COIH=DEAD0001; chk precheck_wrong_coih_object 1 $?
r NO_COIH=1; chk precheck_no_coih 1 $?
ARGS=("${PRE_ARGS[@]}"); ARGS[8]=00000000000000000000000000000000; r; chk precheck_wrong_object_md5 1 $?
has precheck_md5_named "FAIL C2-object-md5" "$O/report.txt"
ARGS=("${PRE_ARGS[@]}"); r NO_GROUP=1; chk precheck_group_missing 1 $?
r NO_VERB=1; chk precheck_verb_missing 1 $?
r HAVE_ACCEPT=1; chk precheck_accept_already_stored 1 $?
r LEGACY_VERDICT=window; chk precheck_wrong_legacy_verdict 1 $?
r NEW_VERDICT=apple-entries; chk precheck_new_must_be_window 1 $?
r EXTRA_PRED=1; chk precheck_unexpected_prediction 1 $?
r TWO_ADD=1; chk precheck_two_addpartition 1 $?
r DRY_RC=3; chk precheck_dryrun_rc 1 $?
ARGS=("${PRE_ARGS[@]}"); ARGS[10]="addPartition disk9"; r; chk precheck_partition_line 1 $?
ARGS=("${PRE_ARGS[@]}"); ARGS[8]=abc; r; chk precheck_bad_md5_refused 2 $?
ARGS=("${PRE_ARGS[@]}"); ARGS[4]="x;rm"; r; chk precheck_bad_vgid_refused 2 $?
ARGS=("${PRE_ARGS[@]}"); r DISK_STATE=a; mkdir -p "$T/used"; echo x > "$T/used/f"
ARGS=("${PRE_ARGS[@]}"); : > "$LOG"; env -i PATH="$T/bin" LOG="$LOG" VGID="$VG" "$T/bin/sh" "$G/live-adopt.sh" "${ARGS[@]}" --out "$T/used" > "$T/out" 2>&1; chk precheck_refuses_used_out 2 $?

# s8 and rollback against captured texts
cat > "$T/seal.json" <<'X'
{"install_id8": "a1b2c3d4", "mode": 2, "window_line": "window=0x10-0x20+0x30-0x40", "keyset_line": "sb: keyset pk=aa kek=bb db=cc"}
X
cat > "$T/good.log" <<'X'
nvme: build WRITE-CAPABLE profile=release lab-hold=1
sb: keyset pk=aa kek=bb db=cc
obslot: id=a1b2c3d4 vgid=ok mode=2 src=measured
window=0x10-0x20+0x30-0x40
mtfw: load ok src=slot (0 touch reports, 194 ms after upload)
wlan: fw ok src=esp pin=slot
X
S8=(s8 --log "$T/good.log" --seal "$T/seal.json")
ARGS=("${S8[@]}"); r; chk s8_pass 0 $?
has s8_report "GATE live-adopt-s8: PASS" "$O/report.txt"
sed 's/id=a1b2c3d4/id=b10e24d8/' "$T/good.log" > "$T/bad-id.log"
ARGS=(s8 --log "$T/bad-id.log" --seal "$T/seal.json"); r; chk s8_wrong_id 1 $?
sed 's/0x40/0x41/' "$T/good.log" > "$T/bad-win.log"
ARGS=(s8 --log "$T/bad-win.log" --seal "$T/seal.json"); r; chk s8_refused_window 1 $?
sed 's/pk=aa/pk=zz/' "$T/good.log" > "$T/bad-ks.log"
ARGS=(s8 --log "$T/bad-ks.log" --seal "$T/seal.json"); r; chk s8_keyset_differs 1 $?
sed 's/lab-hold=1/lab-hold=0/' "$T/good.log" > "$T/bad-prof.log"
ARGS=(s8 --log "$T/bad-prof.log" --seal "$T/seal.json"); r; chk s8_profile_differs 1 $?
grep -v wlan "$T/good.log" > "$T/no-wlan.log"
ARGS=(s8 --log "$T/no-wlan.log" --seal "$T/seal.json"); r; chk s8_needs_wlan 1 $?
sed 's/"keyset_line": "[^"]*"/"keyset_line": null/' "$T/seal.json" > "$T/seal-nok.json"
ARGS=(s8 --log "$T/good.log" --seal "$T/seal-nok.json"); r; chk s8_seal_without_keyset 1 $?
echo '{' > "$T/seal-bad.json"
ARGS=(s8 --log "$T/good.log" --seal "$T/seal-bad.json"); r; chk s8_unusable_seal 2 $?
ARGS=(s8 --log "$T/none.log" --seal "$T/seal.json"); r; chk s8_missing_log 64 $?

sed 's/src=slot/src=embedded/; /wlan/d; /sb: keyset/d' "$T/good.log" > "$T/rb.log"
ARGS=(rollback --log "$T/rb.log" --seal "$T/seal-nok.json"); r; chk rollback_pass_embedded_no_wlan 0 $?
has rollback_report "GATE live-adopt-rollback: PASS" "$O/report.txt"
ARGS=(rollback --log "$T/bad-id.log" --seal "$T/seal-nok.json"); r; chk rollback_wrong_id 1 $?
ARGS=(rollback --log "$T/bad-win.log" --seal "$T/seal-nok.json"); r; chk rollback_refused_window 1 $?
ARGS=(bogus); r; chk unknown_phase 64 $?
sh -n "$G/live-adopt.sh" && head -2 "$G/live-adopt.sh" | grep -q SPDX && ok syntax || bad syntax
[ $fail = 0 ] && echo "test_live_adopt: PASS" || { echo "test_live_adopt: FAIL"; exit 1; }
