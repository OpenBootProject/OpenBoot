#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# gates/c9-accept.sh (the accept rehearsal) against a fake diskutil/nvram that edit a synthetic GPT image: no real tool is reached.
set -u
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
G=$ROOT/tools/obinstall/gates
T=$(mktemp -d); trap '[ -n "${KEEP:-}" ] || rm -rf "$T"' EXIT
fail=0
ok() { echo "ok $1"; }
bad() { echo "FAIL $1${2:+ ($2)}"; fail=1; }
chk() { if [ "$2" = "$3" ]; then ok "$1"; else bad "$1" "rc $3, want $2"; fi; }
has() { grep -q -- "$2" "$3" 2>/dev/null && ok "$1" || bad "$1" "no '$2' in $3"; }
hasnt() { grep -q -- "$2" "$3" 2>/dev/null && bad "$1" "found '$2' in $3" || ok "$1"; }

B=$T/bin; mkdir -p "$B"
for t in sh bash cat grep sed tr cut awk wc dirname head tail ls mkdir cmp tee rm md5sum python3 env; do ln -s "$(command -v "$t")" "$B/$t"; done
printf '#!/bin/sh\n[ "$1" = "-q" ] && shift\nexec md5sum "$1" | cut -d" " -f1\n' > "$B/md5"
printf '#!/bin/sh\nexec python3 -I %s diskutil "$@"\n' "$ROOT/tests/installer_host/fakes/c9fake.py" > "$B/diskutil"
printf '#!/bin/sh\nexec python3 -I %s nvram "$@"\n' "$ROOT/tests/installer_host/fakes/c9fake.py" > "$B/nvram"
cat > "$B/dd" <<'X'
#!/bin/sh
# the whole disk is dump.bin: 6 head blocks, then the 5 tail blocks
for a; do case $a in skip=*) S=1 ;; of=*) OF=${a#of=} ;; esac; done
if [ -n "${S:-}" ]; then tail -c +24577 "$C9_DIR/dump.bin" > "$OF"; else head -c 24576 "$C9_DIR/dump.bin" > "$OF"; fi
X
cat > "$B/bputil" <<'X'
#!/bin/sh
echo "bputil $*" >> "$C9_DIR/log"
echo "Security Mode: Permissive"
echo "CustomKC or fuOS Image4 Hash            (coih): ${COIH:-55AD19C8}"
X
cat > "$T/obinstall" <<'X'
#!/bin/sh
echo "obinstall $*" >> "$C9_DIR/log"
read -r l; [ "$l" = accept ] || exit 1
[ -z "${ACCEPT_FAIL:-}" ] || exit 1
v=4F4241434331B10E24D8$(printf '%088d' 0)
[ -z "${ACCEPT_BAD:-}" ] || v=ABCD
printf '%s\t%s\n' "FD403708-AA82-4678-8ABD-058176114E5A:ob-apple-accept" "$v" >> "$C9_DIR/nvram.txt"
echo "accepted: read back"
X
chmod +x "$B/md5" "$B/diskutil" "$B/nvram" "$B/dd" "$B/bputil" "$T/obinstall"

# the disk: gptfake's layout; anchor = WinRE, gap A 40000000-40634999, the 1 MiB Basic Data partition lands at 40000000-40000255
export ROOT
python3 -I - "$T" <<'P' > "$T/anchor"
import sys, os, uuid
sys.path.insert(0, os.environ["ROOT"] + "/tests/installer_host/fakes")
import gptfake
from gptfake import gptread, G
open(sys.argv[1] + "/base.bin", "wb").write(gptread.encode(gptfake.gpt()))
print(str(uuid.UUID(bytes_le=G.uid(4))).upper())
P
AG=$(cat "$T/anchor")
head -c 24576 "$T/base.bin" > "$T/h"; tail -c +24577 "$T/base.bin" > "$T/t"
HMD=$(md5sum "$T/h" | cut -d' ' -f1); TMD=$(md5sum "$T/t" | cut -d' ' -f1)
VG=11111111-2222-3333-4444-555555555555
COIH=55AD19C8
PRE=$T/preboot
OBJ=$PRE/boot/AB12/System/Library/Caches/com.apple.kernelcaches/kernelcache.custom.$COIH
mkdir -p "$(dirname "$OBJ")"; echo obj > "$OBJ"; echo decoy > "$(dirname "$OBJ")/kernelcache.custom.07E315A4"

n=0
newrun() { # fresh disk image state, fresh state dir
    n=$((n + 1)); S=$T/s$n
    export C9_DIR=$T/d$n; mkdir -p "$C9_DIR"
    cp "$T/base.bin" "$C9_DIR/dump.bin"; echo '{"epoch": 0, "counter": 1000}' > "$C9_DIR/meta.json"
}
run() { # phase args... (env from the caller)
    ph=$1; shift
    env -i PATH="$B" C9_DIR="$C9_DIR" OB_GATE_ACK="${ACK-C9}" C9_MISPLACE="${C9_MISPLACE:-}" C9_NOERASE="${C9_NOERASE:-}" C9_ERASE_FAIL="${C9_ERASE_FAIL:-}" \
        C9_ERASE_TAMPER="${C9_ERASE_TAMPER:-}" COIH="${COIH_ENV:-$COIH}" ACCEPT_FAIL="${ACCEPT_FAIL:-}" ACCEPT_BAD="${ACCEPT_BAD:-}" \
        "$B/sh" "$G/c9-accept.sh" "$ph" --state "$S" --disk disk0 --anchor-slice "${ASL:-disk0s6}" --anchor-guid "${AG_ARG:-$AG}" \
        --gap-first "${GF:-40000000}" --gap-last "${GL:-40634999}" --expect-range "${EXPR:-40000000-40000255}" \
        --baseline-head-md5 "${HM_ARG:-$HMD}" --baseline-tail-md5 "${TM_ARG:-$TMD}" "$@" > "$T/out" 2>&1
}
ACC=(--obinstall "$T/obinstall" --vgid $VG --preboot "$PRE" --install-id-prefix B10E24D8)
acceptrun() { printf 'accept\n' | run accept "${ACC[@]}"; }

# ---- the full rehearsal
newrun
run add; chk add_pass 0 $?
has add_report "GATE C9-add: PASS" "$S/out-add/report.txt"
has add_ran_addpartition "diskutil addPartition disk0s6 %EBD0A0A2-B9E5-4433-87C0-68B6B72699C7% %noformat% 1048576B" "$C9_DIR/log"
run add; chk add_twice_refused 2 $?
acceptrun; chk accept_pass 0 $?
has accept_pass_report "GATE C9-accept: PASS" "$S/out-accept/report.txt"
has accept_object_by_coih "accept-apple --vgid $VG --object $OBJ" "$C9_DIR/log"
hasnt accept_never_decoy "kernelcache.custom.07E315A4" "$C9_DIR/log"
has accept_read_back "PASS accept-read-back" "$S/out-accept/report.txt"
acceptrun; chk accept_twice_refused 2 $?
printf 'accept: offer why=apple-count\n' > "$T/hold1"
printf 'accept: offer\n!accept: accepted\n' > "$T/exp1"
run check --hold-log "$T/hold1" --expect-file "$T/exp1"; chk check_offer_pass 0 $?
printf 'accept: accepted\nwindow=ok\n' > "$T/hold2"
printf 'accept: accepted\n!accept: offer\n' > "$T/exp2"
run check --hold-log "$T/hold2" --expect-file "$T/exp2"; chk check_accepted_pass 0 $?
printf 'accept: accepted\n' > "$T/exp3"
run check --hold-log "$T/hold1" --expect-file "$T/exp3"; chk check_wrong_hold_fails 1 $?
printf '!accept:\n' > "$T/exp4"; : > "$T/hold3"
run check --hold-log "$T/hold3" --expect-file "$T/exp4"; chk check_none_pass 0 $?
run check --hold-log "$T/hold1" --expect-file "$T/exp4"; chk check_none_but_line_present_fails 1 $?
run undo; chk undo_pass 0 $?
has undo_report "GATE C9-undo: PASS" "$S/out-undo/report.txt"
has undo_md5_baseline "PASS gpt-md5-baseline" "$S/out-undo/report.txt"
has undo_nvram_delete "nvram -d FD403708-AA82-4678-8ABD-058176114E5A:ob-apple-accept" "$C9_DIR/log"
cmp -s "$C9_DIR/dump.bin" "$T/base.bin" && ok undo_image_equals_baseline || bad undo_image_equals_baseline
run undo; chk undo_twice_refused 2 $?
# only the planned disk commands ran
grep '^diskutil' "$C9_DIR/log" | grep -Ev '^diskutil (info -plist [A-Za-z0-9-]+|addPartition disk0s6 %EBD0A0A2-B9E5-4433-87C0-68B6B72699C7% %noformat% 1048576B|eraseVolume free free disk0s[0-9]+)$' > "$T/viol" \
    && bad only_planned_diskutil "$(cat "$T/viol")" || ok only_planned_diskutil

# ---- a lower-case --install-id-prefix matches the upper-case stored value
newrun; run add; printf 'accept\n' | run accept --obinstall "$T/obinstall" --vgid $VG --preboot "$PRE" --install-id-prefix b10e24d8; chk accept_lower_case_prefix_pass 0 $?
has accept_lower_case_read_back "PASS accept-read-back" "$S/out-accept/report.txt"

# ---- order enforcement
newrun; acceptrun; chk accept_before_add_refused 2 $?
newrun; run undo; chk undo_before_add_refused 2 $?
newrun; run check --hold-log "$T/hold1" --expect-file "$T/exp1"; chk check_before_add_refused 2 $?
newrun; run add; run undo; acceptrun; chk accept_after_undo_refused 2 $?

# ---- refusals before any write
newrun; ACK= run add; chk add_needs_ack 2 $?
[ ! -e "$C9_DIR/log" ] && ok add_no_ack_runs_nothing || bad add_no_ack_runs_nothing
newrun; HM_ARG=$(printf '%032d' 0) run add; chk add_baseline_md5_mismatch_refuses 1 $?
hasnt add_baseline_mismatch_no_write "addPartition" "$C9_DIR/log"
newrun; ASL=disk0s5 run add; chk add_anchor_slice_mismatch_refuses 1 $?
hasnt add_anchor_mismatch_no_write "addPartition" "$C9_DIR/log"
newrun; AG_ARG=00000000-0000-0000-0000-000000000001 run add; chk add_unknown_anchor_guid_refuses 1 $?
hasnt add_unknown_anchor_no_write "addPartition" "$C9_DIR/log"
newrun; GL=40634998 run add; chk add_gap_differs_refuses 1 $?
hasnt add_gap_differs_no_write "addPartition" "$C9_DIR/log"
newrun; GF=40000001 run add; chk add_gap_start_differs_refuses 1 $?
newrun; EXPR=40000256-40000511 run add; chk add_placement_rule_mismatch_refuses 1 $?
has add_placement_reason "placement-rule" "$S/out-add/report.txt"
hasnt add_placement_no_write "addPartition" "$C9_DIR/log"
newrun; run add --size-bytes 2097152; chk add_size_differs_refuses 1 $?
hasnt add_size_differs_no_write "addPartition" "$C9_DIR/log"
newrun; run add --bogus 1; chk add_unknown_option 64 $?
newrun; GF=4x run add; chk add_nondecimal_refused 2 $?

# ---- a wrong placement after the write fails loudly, undo still cleans up
newrun; C9_MISPLACE=256 run add; chk add_misplaced_partition_fails 1 $?
has add_misplaced_reported "FAIL placement-after" "$S/out-add/report.txt"

# ---- accept failures
newrun; run add; ACCEPT_FAIL=1 acceptrun; chk accept_failure_fails 1 $?
newrun; run add; ACCEPT_BAD=1 acceptrun; chk accept_bad_stored_value_fails 1 $?
newrun; run add; COIH_ENV=DEAD acceptrun; chk accept_no_object_for_coih_fails 1 $?
hasnt accept_no_object_no_call "accept-apple" "$C9_DIR/log"
newrun; run add; printf 'FD403708-AA82-4678-8ABD-058176114E5A:ob-apple-accept\tOLD\n' > "$C9_DIR/nvram.txt"; acceptrun; chk accept_refuses_when_already_set 1 $?
hasnt accept_already_set_no_call "accept-apple" "$C9_DIR/log"

# ---- undo: a changed table or md5 after the erase FAILS loudly
newrun; run add; C9_NOERASE=1 run undo; chk undo_partition_left_fails 1 $?
has undo_partition_left_reported "FAIL gpt-md5-baseline" "$S/out-undo/report.txt"
has undo_partition_left_banner "GPT DIFFERS FROM THE BASELINE" "$S/out-undo/report.txt"
newrun; run add; C9_ERASE_TAMPER=1 run undo; chk undo_other_entry_changed_fails 1 $?
has undo_tamper_reported "FAIL table-restored" "$S/out-undo/report.txt"
newrun; run add; HM_ARG=$(printf '%032d' 1) run undo; chk undo_baseline_args_must_match_add 1 $?
hasnt undo_baseline_args_no_erase "eraseVolume" "$C9_DIR/log"
# undo order: the accept is deleted only after the erase worked and the GPT is verified; a failed erase keeps it
newrun; run add; acceptrun; C9_ERASE_FAIL=1 run undo; chk undo_erase_failure_fails 1 $?
has undo_erase_failure_reported "FAIL erase-free" "$S/out-undo/report.txt"
has undo_erase_failure_recovery_line "RECOVERY" "$S/out-undo/report.txt"
hasnt undo_erase_failure_keeps_accept_no_nvram_delete "nvram -d" "$C9_DIR/log"
grep -q 'ob-apple-accept' "$C9_DIR/nvram.txt" && ok undo_erase_failure_accept_still_set || bad undo_erase_failure_accept_still_set
run undo; chk undo_rerun_after_failed_erase_pass 0 $?
[ ! -s "$C9_DIR/nvram.txt" ] && ok undo_rerun_deletes_accept || bad undo_rerun_deletes_accept
newrun; run add; acceptrun; C9_NOERASE=1 run undo; chk undo_partition_left_with_accept_fails 1 $?
hasnt undo_partition_left_keeps_accept "nvram -d" "$C9_DIR/log"
newrun; run add; acceptrun; C9_ERASE_TAMPER=1 run undo; chk undo_tamper_with_accept_fails 1 $?
hasnt undo_tamper_keeps_accept "nvram -d" "$C9_DIR/log"
# undo also removes the accept
newrun; run add; acceptrun; run undo; chk undo_after_accept_pass 0 $?
[ ! -s "$C9_DIR/nvram.txt" ] && ok undo_after_accept_nvram_empty || bad undo_after_accept_nvram_empty "$(cat "$C9_DIR/nvram.txt")"

[ $fail = 0 ] && echo "test_c9_gate: PASS" || echo "test_c9_gate: FAIL"
exit $fail
