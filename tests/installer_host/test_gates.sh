#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# The installer hardware-gate scripts (tools/obinstall/gates) against fakes: no real tool is reached, nothing is run on hardware.
set -u
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
G=$ROOT/tools/obinstall/gates
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
fail=0
ok() { echo "ok $1"; }
bad() { echo "FAIL $1${2:+ ($2)}"; fail=1; }
chk() { if [ "$2" = "$3" ]; then ok "$1"; else bad "$1" "rc $3, want $2"; fi; }
has() { grep -q -- "$2" "$3" 2>/dev/null && ok "$1" || bad "$1" "no '$2' in $3"; }
hasnt() { grep -q -- "$2" "$3" 2>/dev/null && bad "$1" "found '$2' in $3" || ok "$1"; }

mkdir -p "$T/bin"
for t in sh bash cat grep sed tr cut awk wc dirname head ls dd mkdir cmp tee rm md5sum; do ln -s "$(command -v "$t")" "$T/bin/$t"; done
printf '#!/bin/sh\n[ "$1" = "-q" ] && shift\nexec md5sum "$1" | cut -d" " -f1\n' > "$T/bin/md5"
cat > "$T/bin/diskutil" <<'X'
#!/bin/sh
echo "diskutil $*" >> "$LOG"
echo "<plist>disk $DISK_STATE</plist>"
X
cat > "$T/bin/nvram" <<'X'
#!/bin/sh
echo "nvram $*" >> "$LOG"
# models macOS 27.3: `-p` lists Apple-GUID variables only, an ob-* variable is readable by its full GUID:name and nowhere else.
# NVRAM_DRIFT: an Apple variable listed by -p changes on the second -p of a run; OBVAR_DRIFT: ob-default changes on its second read by name.
cnt() { c=$(cat "$T_STATE/$1" 2>/dev/null || echo 0); echo $((c + 1)) > "$T_STATE/$1"; echo "$c"; }
case "$1" in
  -p)
    c=$(cnt nvp)
    [ -n "${NVRAM_DRIFT:-}" ] && [ "$c" -ge 1 ] && echo "boot-args	changed"
    echo "boot-volume	x" ;;
  FD403708-AA82-4678-8ABD-058176114E5A:ob-*)
    n=${1#*:}
    if [ "$n" = ob-default ]; then
        c=$(cnt nvd)
        if [ -n "${OBVAR_DRIFT:-}" ] && [ "$c" -ge 1 ]; then printf '%s\tesp:CHANGED\n' "$n"; else printf '%s\tmacos\n' "$n"; fi
    else
        echo "nvram: Error getting variable - '$n': (iokit/common) data was not found" >&2; exit 1
    fi ;;
  *) echo "nvram: unexpected $*" >&2; exit 1 ;;
esac
X
cat > "$T/bin/bless" <<'X'
#!/bin/sh
echo "bless $*" >> "$LOG"
echo "/dev/${BOOT_DEV:-disk3s1}"
X
cat > "$T/bin/obnvram" <<'X'
#!/bin/sh
echo "obnvram $*" >> "$LOG"
[ -z "${OBNVRAM_FAIL:-}" ]
X
# fake obinstall: behaviour from FAKE_MODE
cat > "$T/obinstall" <<'X'
#!/bin/sh
echo "obinstall $*" >> "$LOG"
case "$1" in
  install)
    case "$*" in
      *--dry-run*--legacy-vgid*) echo "prediction: legacy -> ${LEGACY_VERDICT:-apple-entries}"; exit ${DRY_RC:-0} ;;
      *--dry-run*) echo "prediction: legacy -> apple-entries"; echo "prediction: new -> ${NEW_VERDICT:-window}"; exit 0 ;;
      *--stub-only*)
        [ "${INSTALL_FAIL:-}" = 1 ] && { echo "STOPPED after a write"; exit 4; }
        echo "prediction: legacy -> apple-entries"; echo "prediction: new -> ${NEW_VERDICT:-window}"; exit 0 ;;
    esac ;;
  accept-apple) read -r l; [ "$l" = accept ] || exit 1; [ -z "${ACCEPT_FAIL:-}" ]; exit $? ;;
  remove) read -r l; [ "$l" = remove ] || exit 1; echo "removed; every remaining entry is unchanged"; exit ${REMOVE_RC:-0} ;;
  verify) if [ -n "${VERIFY_BAD:-}" ]; then echo "FAIL apple-set        differs"; exit 1; fi; echo "PASS apple-set        equals"; exit 0 ;;
esac
exit 0
X
chmod +x "$T/bin/md5" "$T/bin/diskutil" "$T/bin/nvram" "$T/bin/bless" "$T/bin/obnvram" "$T/obinstall"
export LOG=$T/log T_STATE=$T/state; mkdir -p "$T_STATE"
r() { # script args... (env from caller); fresh out dir name in $O
    : > "$LOG"; rm -rf "$T_STATE"; mkdir -p "$T_STATE"
    env -i PATH="$T/bin" LOG="$LOG" T_STATE="$T_STATE" DISK_STATE="${DISK_STATE:-a}" NVRAM_DRIFT="${NVRAM_DRIFT:-}" OBVAR_DRIFT="${OBVAR_DRIFT:-}" LEGACY_VERDICT="${LEGACY_VERDICT:-}" \
        NEW_VERDICT="${NEW_VERDICT:-}" DRY_RC="${DRY_RC:-}" INSTALL_FAIL="${INSTALL_FAIL:-}" ACCEPT_FAIL="${ACCEPT_FAIL:-}" REMOVE_RC="${REMOVE_RC:-}" \
        VERIFY_BAD="${VERIFY_BAD:-}" OBNVRAM_FAIL="${OBNVRAM_FAIL:-}" BOOT_DEV="${BOOT_DEV:-}" OB_GATE_ACK="${ACK:-}" "$T/bin/sh" "$@" > "$T/out" 2>&1
}
VG=11111111-2222-3333-4444-555555555555

# ---- G4a
n=0; o() { n=$((n + 1)); O=$T/o$n; }
o; r "$G/g4a.sh" --out "$O" --obinstall "$T/obinstall" --legacy-vgid $VG; chk g4a_pass 0 $?
has g4a_report "GATE g4a: PASS" "$O/report.txt"
grep -E '^(diskutil|nvram|obinstall)' "$LOG" | grep -Ev '^(diskutil list -plist|nvram -p|nvram FD403708-AA82-4678-8ABD-058176114E5A:ob-[a-z-]+|obinstall install --dry-run( --legacy-vgid [0-9A-F-]+| --stub-only))$' > "$T/viol" && bad g4a_only_read_only_commands "$(cat "$T/viol")" || ok g4a_only_read_only_commands
o; NVRAM_DRIFT=1 r "$G/g4a.sh" --out "$O" --obinstall "$T/obinstall" --legacy-vgid $VG; chk g4a_nvram_drift_fails 1 $?
has g4a_nvram_reported "FAIL nvram-unchanged" "$O/report.txt"
o; OBVAR_DRIFT=1 r "$G/g4a.sh" --out "$O" --obinstall "$T/obinstall" --legacy-vgid $VG; chk g4a_obvar_drift_fails 1 $?
has g4a_obvar_reported "FAIL nvram-unchanged" "$O/report.txt"
has g4a_obvar_read_by_name "ob-default" "$O/before.nvram.txt"
o; NEW_VERDICT=apple-entries r "$G/g4a.sh" --out "$O" --obinstall "$T/obinstall" --legacy-vgid $VG; chk g4a_new_must_be_window 1 $?
o; LEGACY_VERDICT=wrong-window r "$G/g4a.sh" --out "$O" --obinstall "$T/obinstall" --legacy-vgid $VG; chk g4a_legacy_verdict_checked 1 $?
o; DRY_RC=3 r "$G/g4a.sh" --out "$O" --obinstall "$T/obinstall" --legacy-vgid $VG; chk g4a_dryrun_rc_checked 1 $?
echo gpt1 > "$T/g1"; echo gpt1 > "$T/g2"; echo gpt2 > "$T/g3"
o; r "$G/g4a.sh" --out "$O" --obinstall "$T/obinstall" --legacy-vgid $VG --gpt-file "$T/g1" --expect-gpt "$T/g2"; chk g4a_gpt_equal 0 $?
o; r "$G/g4a.sh" --out "$O" --obinstall "$T/obinstall" --legacy-vgid $VG --gpt-file "$T/g1" --expect-gpt "$T/g3"; chk g4a_gpt_differs 1 $?
head -c 8192 /dev/zero > "$T/dev"; printf 'obslot: id=x' | dd of="$T/dev" bs=1 seek=4096 conv=notrunc 2>/dev/null
o; r "$G/g4a.sh" --out "$O" --obinstall "$T/obinstall" --legacy-vgid $VG --log-dev "$T/dev" --log-lba 1 --log-count 1; chk g4a_obllog_read 0 $?
o; r "$G/g4a.sh" --out "$O" --obinstall "$T/obinstall" --legacy-vgid $VG --log-dev "$T/dev" --log-lba 0 --log-count 1; chk g4a_obllog_without_obslot_fails 1 $?
o; r "$G/g4a.sh" --out "$O" --obinstall "$T/obinstall" --legacy-vgid 'x;rm'; chk g4a_bad_vgid 2 $?
mkdir -p "$T/used"; echo x > "$T/used/f"
r "$G/g4a.sh" --out "$T/used" --obinstall "$T/obinstall" --legacy-vgid $VG; chk g4a_refuses_used_out_dir 2 $?

# ---- G4b pre-flight: a real kit made by mkkit
python3 -I - "$T" <<'P'
import sys
t = sys.argv[1]; N = 50331648
def obj(name, tag, slot=True):
    b = bytearray(N); b[:len(tag)] = tag; b[41648128:41648136] = b"OBFDPKG1"
    if slot: b[41648128 + 16384:41648128 + 16392] = b"OBSLOT01"
    open(t + "/" + name, "wb").write(b)
obj("new", b"new"); obj("h4", b"h4", False)
P
python3 -I "$ROOT/tools/install/mkkit.py" --object "$T/new" --rollback h4="$T/h4" --require-slot --vgid $VG --volume /Volumes/x --out "$T/kit" > /dev/null
H4=$(md5sum "$T/h4" | cut -d' ' -f1)
o; r "$G/g4b-preflight.sh" --out "$O" --kit "$T/kit/obinstall" --rollback-md5 h4=$H4; chk g4b_preflight_pass 0 $?
has g4b_md5_table "openboot-nobx-kc.macho" "$O/md5-table.txt"
o; r "$G/g4b-preflight.sh" --out "$O" --kit "$T/kit/obinstall" --rollback-md5 h4=00000000000000000000000000000000; chk g4b_wrong_rollback_md5 1 $?
printf 'Z' | dd of="$T/kit/obinstall/openboot-nobx-kc.macho" bs=1 seek=100 conv=notrunc 2>/dev/null
o; r "$G/g4b-preflight.sh" --out "$O" --kit "$T/kit/obinstall" --rollback-md5 h4=$H4; chk g4b_corrupt_object 1 $?
python3 -I "$ROOT/tools/install/mkkit.py" --object "$T/new" --rollback h4="$T/h4" --vgid $VG --volume /Volumes/x --out "$T/kit2" > /dev/null
o; r "$G/g4b-preflight.sh" --out "$O" --kit "$T/kit2/obinstall" --rollback-md5 h4=$H4; chk g4b_kit_without_require_slot 1 $?
o; r "$G/g4b-preflight.sh" --out "$O" --kit "$T/kit/obinstall"; chk g4b_needs_rollback_table 64 $?

# ---- G4c1 evening
EV=("$G/g4c1-evening.sh" --obinstall "$T/obinstall" --legacy-vgid $VG --other-mount /Volumes/L --other-dev disk3s1)
o; ACK= r "${EV[@]}" --out "$O"; chk g4c1_needs_ack 2 $?
[ ! -s "$LOG" ] && ok g4c1_no_ack_runs_nothing || bad g4c1_no_ack_runs_nothing "$(cat "$LOG")"
o; ACK=g4c1-evening r "${EV[@]}" --out "$O"; chk g4c1_evening_pass 0 $?
has g4c1_ran_install "obinstall install --stub-only --no-log --stop-before-handoff" "$LOG"
has g4c1_ran_accept "obinstall accept-apple --vgid $VG" "$LOG"
hasnt g4c1_no_rollback_on_success "remove --stub-only" "$LOG"
o; ACK=g4c1-evening INSTALL_FAIL=1 r "${EV[@]}" --out "$O"; chk g4c1_install_fail_rolls_back 1 $?
has g4c1_rollback_ran "obinstall remove --stub-only --legacy-vgid $VG --other-mount /Volumes/L --other-dev disk3s1" "$LOG"
hasnt g4c1_no_accept_after_failure "accept-apple" "$LOG"
o; ACK=g4c1-evening NEW_VERDICT=apple-entries r "${EV[@]}" --out "$O"; chk g4c1_bad_prediction_rolls_back 1 $?
has g4c1_prediction_rollback "remove --stub-only" "$LOG"
o; ACK=g4c1-evening ACCEPT_FAIL=1 r "${EV[@]}" --out "$O"; chk g4c1_accept_fail_rolls_back 1 $?
has g4c1_accept_rollback "remove --stub-only" "$LOG"
o; ACK=g4c1-evening NVRAM_DRIFT=1 r "${EV[@]}" --out "$O"; chk g4c1_nvram_write_rolls_back 1 $?
has g4c1_nvram_rollback "remove --stub-only" "$LOG"
o; ACK=g4c1-evening OBVAR_DRIFT=1 r "${EV[@]}" --out "$O"; chk g4c1_obvar_write_rolls_back 1 $?
has g4c1_obvar_rollback "remove --stub-only" "$LOG"

# ---- G4d
echo '{}' > "$T/seal.json"
D=("$G/g4d.sh" --obinstall "$T/obinstall" --legacy-vgid $VG --legacy-seal "$T/seal.json" --other-mount /Volumes/L --other-dev disk3s1)
o; ACK= r "${D[@]}" --out "$O"; chk g4d_needs_ack 2 $?
[ ! -s "$LOG" ] && ok g4d_no_ack_runs_nothing || bad g4d_no_ack_runs_nothing
o; ACK=g4d r "${D[@]}" --out "$O"; chk g4d_pass 0 $?
has g4d_clears_accept "obnvram clear apple-accept" "$LOG"
o; ACK=g4d REMOVE_RC=4 r "${D[@]}" --out "$O"; chk g4d_remove_fail_stops 1 $?
hasnt g4d_no_clear_after_failed_remove "obnvram" "$LOG"
o; ACK=g4d BOOT_DEV=disk9s1 r "${D[@]}" --out "$O"; chk g4d_wrong_default 1 $?
o; ACK=g4d VERIFY_BAD=1 r "${D[@]}" --out "$O"; chk g4d_apple_set_differs 1 $?
o; ACK=g4d OBNVRAM_FAIL=1 r "${D[@]}" --out "$O"; chk g4d_clear_fail 1 $?
# every script is syntactically valid POSIX sh and has the SPDX header
for f in "$G"/*.sh; do sh -n "$f" && head -2 "$f" | grep -q SPDX && ok "syntax:$(basename "$f")" || bad "syntax:$(basename "$f")"; done
[ $fail = 0 ] && echo "test_gates: PASS" || { echo "test_gates: FAIL"; exit 1; }
