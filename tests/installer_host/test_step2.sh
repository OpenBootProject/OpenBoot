#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# Step 2 (Task 4.11) under a 1TR-like PATH: real md5, fake bputil (stateful policy), kmutil, diskutil, reboot. Generated with
# step2gen.py; no real tool is reached and no disk is touched.
set -u
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
SRC=$ROOT/tools/obinstall/src
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
fail=0
ok() { echo "ok $1"; }
bad() { echo "FAIL $1${2:+ ($2)}"; [ -f "$T/out" ] && sed 's/^/    /' "$T/out" | tail -12; fail=1; }
chk() { if [ "$2" = "$3" ]; then ok "$1"; else bad "$1" "rc $3, want $2"; fi; }
has() { grep -q -- "$2" "$3" && ok "$1" || bad "$1" "no '$2' in $3"; }
hasnt() { grep -q -- "$2" "$3" && bad "$1" "found '$2' in $3" || ok "$1"; }

mkdir -p "$T/bin" "$T/ropt"
for t in sh bash cat grep tr cut awk wc dirname head sed ls dd mkdir cp mv rm sync; do ln -s "$(command -v "$t")" "$T/bin/$t"; done
printf '#!/bin/sh\n[ "$1" = "-q" ] && shift\nif [ $# -gt 0 ]; then exec md5sum "$1" | cut -d" " -f1; else exec md5sum | cut -d" " -f1; fi\n' > "$T/bin/md5"
printf '#!/bin/sh\necho "reboot" >> "$LOG"\n' > "$T/bin/reboot"
# mount -u -w <vol>: records whether a result file already existed on the volume (it must not)
cat > "$T/bin/mount" <<'X'
#!/bin/sh
if [ -e "$3/OpenBoot/step2-result.txt" ]; then echo "mount $* written-before" >> "$LOG"; else echo "mount $* clean" >> "$LOG"; fi
[ -n "${MOUNTFAIL:-}" ] && { echo "mount: cannot remount" >&2; exit 1; }
exit 0
X
# bputil: -d -v prints the policy from files in $ST; -n / -n -k change it
cat > "$T/bin/bputil" <<'X'
#!/bin/sh
echo "bputil $*" >> "$LOG"
case "$*" in
  "-j -d -v "*)
    case "${JMODE:-json}" in
      fail) exit 1 ;;
      nokey) echo '{ "security_mode" : "permissive" }' ;;
      *) [ "${PAIRED:-1}" = 1 ] && pj=true || pj=false   # real shape (C1): no "OS Pairing Status" key; properly_paired, os_paired_to_current
         printf '{\n  "2F000001-0000-4000-8000-AF000000001C" : {\n    "properly_paired" : %s,\n    "os_paired_to_current" : false,\n    "note" : "%s"\n  }\n}\n' "$pj" "$([ "${ONETRUE:-1}" = 1 ] && echo 'one true recoveryOS')" ;;
    esac ;;
  "-d -v "*)
    echo "OS Pairing Status                             : Not Paired"   # real: printed for every group, so never evidence
    [ "${PAIRED:-1}" = 1 ] && echo "Pairing Integrity                             : Valid" || echo "Pairing Integrity                             : Invalid"
    [ "${ONETRUE:-1}" = 1 ] && echo "one true recoveryOS"
    [ -f "$ST/permissive" ] && echo "Security Mode: Permissive" || echo "Security Mode: Full"
    echo "coih: ${COIH:-0123456789ABCDEF}" ;;
  "-n -k -v "*) [ -n "${BPUTIL_FAIL:-}" ] && exit 1; : > "$ST/permissive"; : > "$ST/kexts" ;;
  "-n -v "*) [ -n "${BPUTIL_FAIL:-}" ] && exit 1; : > "$ST/permissive" ;;
esac
exit 0
X
# kmutil configure-boot -c <obj> -v <vol>
cat > "$T/bin/kmutil" <<'X'
#!/bin/sh
echo "kmutil $*" >> "$LOG"
case "$KMODE" in
  fail) echo "kmutil: error: could not write the boot object"; exit 1 ;;
  failnew) case "$3" in */rollback/*) ;; *) echo "kmutil: error: could not write the boot object"; exit 1 ;; esac ;;
  kextalways) echo "kmutil: error: the security policy does not allow kernel extensions"; exit 1 ;;
  nokext) [ -f "$ST/kexts" ] || { echo "kmutil: error: the security policy of this volume does not allow kernel extensions (needs Reduced Security with kexts)"; exit 1; } ;;
esac
{ head -c 75 /dev/zero; cat "$3"; head -c 100 /dev/zero; } > "$KCDIR/kernelcache.custom.${SUFFIX:-0123456789ABCDEF}"
X
# diskutil info -plist <path>: the group id of that volume is in <path>/.group
cat > "$T/bin/diskutil" <<'X'
#!/bin/sh
if [ "$1" = info ] && [ "$2" = -plist ]; then
    printf '<plist><dict>\n\t<key>APFSVolumeGroupID</key>\n\t<string>%s</string>\n</dict></plist>\n' "$(cat "$3/.group" 2>/dev/null)"
fi
exit 0
X
chmod +x "$T/bin/mount" "$T/bin/md5" "$T/bin/reboot" "$T/bin/bputil" "$T/bin/kmutil" "$T/bin/diskutil"

python3 -I - "$T" <<'P'
import sys
t = sys.argv[1]
N = 50331648
def obj(name, tag, slot=True):
    b = bytearray(N); b[:len(tag)] = tag
    b[41648128:41648136] = b"OBFDPKG1"
    if slot: b[41648128 + 16384:41648128 + 16392] = b"OBSLOT01"
    open(t + "/" + name, "wb").write(b)
obj("new", b"new"); obj("old", b"old"); obj("other", b"other")
b = bytearray(N); b[:5] = b"older"; open(t + "/older", "wb").write(b)  # predates package and slot
P
VG=11111111-2222-3333-4444-555555555555
OTHERVG=99999999-2222-3333-4444-555555555555
STUBV='26.3 (stub)'; RESTV='26.3'

# fresh environment per case: vols/<name> with .group, state dir, installed-object dir
env_new() { # [rollback]
    rm -rf "$T/e"; mkdir -p "$T/e/vols/zz-real/System/Library/CoreServices" "$T/e/vols/OpenBoot/System/Library/CoreServices" "$T/e/st" "$T/e/kc"
    echo $VG > "$T/e/vols/zz-real/.group"; echo $OTHERVG > "$T/e/vols/OpenBoot/.group"
    # as the hand-off leaves the stub: SystemVersion.plist moved away, the marker enabled
    printf '<plist><dict><key>ProductVersion</key>\n<string>%s</string>\n<key>ProductUserVisibleVersion</key>\n<string>%s</string></dict></plist>\n' "$RESTV" "$STUBV" > "$T/e/vols/zz-real/System/Library/CoreServices/SystemVersion-disabled.plist"
    : > "$T/e/vols/zz-real/.IAPhysicalMedia"
    SYS=$T/e/vols/zz-real
    python3 -I - "$SRC" "$SYS" "$T/new" "${1:+$T/old}" "$VG" "$STUBV" "$RESTV" <<'P' || { echo "FAIL generate"; exit 1; }
import os, sys
sys.path.insert(0, sys.argv[1])
import step2gen as g
g.stage_objects(sys.argv[2], sys.argv[3], sys.argv[5], sys.argv[6], sys.argv[7], sys.argv[4] or None, out=lambda *_: None,
                adopt=bool(os.environ.get("ADOPT")), test=not os.environ.get("NOTEST"))
P
    S2="$SYS/Finish Installation.app/Contents/Resources/step2.sh"
}
LOGF=$T/log
# run <stdin lines...> with env from the caller's variables
run() {
    : > "$LOGF"; if [ $# = 0 ]; then : > "$T/in"; else printf '%s\n' "$@" > "$T/in"; fi
    env -i PATH="$T/bin" LOG="$LOGF" ST="$T/e/st" KCDIR="$T/e/kc" OB_KCDIR_GLOB="$T/e/kc" OB_VOLROOT="$T/e/vols" OB_REBOOT=reboot \
        PAIRED="${PAIRED:-1}" ONETRUE="${ONETRUE:-1}" KMODE="${KMODE:-}" COIH="${COIH:-0123456789ABCDEF}" SUFFIX="${SUFFIX:-0123456789ABCDEF}" BPUTIL_FAIL="${BPUTIL_FAIL:-}" MOUNTFAIL="${MOUNTFAIL:-}" JMODE="${JMODE:-json}" \
        ${DRY:+OB_DRYRUN=1} ${OPENSSL:-OB_NO_OPENSSL=1} "$T/bin/sh" "${SCRIPT:-$S2}" > "$T/out" 2>&1 < "$T/in"
}
RES() { echo "$SYS/OpenBoot/step2-result.txt"; }

# 1 happy path, fresh policy: bputil -n runs, kmutil runs, result file, restore, reboot
env_new; run "" "" ""; chk happy 0 $?
has bputil_n_ran "^bputil -n -v $VG" "$LOGF"
has kmutil_argv "^kmutil configure-boot -c $SYS/OpenBoot/openboot-nobx-kc.macho -v $SYS" "$LOGF"
hasnt no_k_on_plain "bputil -n -k" "$LOGF"
has reboot_after_enter "^reboot" "$LOGF"
has post_check "POST-CHECK OK" "$T/out"
has remount_called "^mount -u -w $SYS clean" "$LOGF"
[ "$(grep -n '^mount' "$LOGF" | head -1 | cut -d: -f1)" -lt "$(grep -n '^bputil -n' "$LOGF" | head -1 | cut -d: -f1)" ] && ok remount_before_policy_change || bad remount_before_policy_change
has pairing_from_json "pairing (bputil -j): properly_paired=true os_paired_to_current=false" "$T/out"
[ ! -e "$SYS/.IAPhysicalMedia" ] && [ -e "$SYS/IAPhysicalMedia-disabled.plist" ] && ok iaphysicalmedia_renamed || bad iaphysicalmedia_renamed
[ ! -e "$SYS/System/Library/CoreServices/SystemVersion-disabled.plist" ] && grep -q "<string>$STUBV</string>" "$SYS/System/Library/CoreServices/SystemVersion.plist" && ok systemversion_restored || bad systemversion_restored
# step2=done in the in-container stub's state file (ob1tr refuses a rerun after it), and only when that kit dir exists
[ ! -e "$SYS/OpenBoot/1tr" ] && ok no_1tr_dir_no_marker || bad no_1tr_dir_no_marker
env_new; mkdir -p "$SYS/OpenBoot/1tr"; echo "fill=ok" > "$SYS/OpenBoot/1tr/state.txt"; run "" "" ""; chk done_marker_run 0 $?
[ "$(tail -1 "$SYS/OpenBoot/1tr/state.txt")" = "step2=done" ] && ok step2_done_marker || bad step2_done_marker
env_new; run "" "" ""
# result_file_written
for k in "vgid=$VG" "branch=plain" "kmutil_rc=0" "bputil_n=done" "status=ok" "object_md5=$(md5sum "$T/new" | cut -d' ' -f1)" "coih=.*0123456789ABCDEF"; do has "result:$k" "$k" "$(RES)"; done

# 2 refusals before any change
env_new; PAIRED=0 run ""; chk not_paired_refuses 2 $?
hasnt not_paired_no_policy_change "bputil -n\|kmutil" "$LOGF"
env_new; ONETRUE=0 run ""; chk not_one_true_refuses 2 $?
hasnt not_one_true_no_change "bputil -n\|kmutil" "$LOGF"
env_new; : > "$T/e/st/permissive"; run "" ""; chk already_permissive 0 $?
hasnt already_permissive_skips_bputil_n "bputil -n" "$LOGF"
has already_permissive_kmutil_runs "^kmutil" "$LOGF"
has permissive_in_result "bputil_n=skipped" "$(RES)"
rm -f "$T/e/st/permissive"

# 2b remount: refused when it fails, nothing written, no policy change
env_new; MOUNTFAIL=1 run "" ""; chk remount_failure_refuses 5 $?
hasnt remount_fail_no_change "bputil -n\|kmutil" "$LOGF"
[ ! -e "$SYS/OpenBoot/step2-result.txt" ] && [ -e "$SYS/.IAPhysicalMedia" ] && ok remount_fail_nothing_written || bad remount_fail_nothing_written
env_new; DRY=1 run "" "" ""; hasnt dryrun_no_remount "^mount" "$LOGF"

# 2c bputil -j checks and the text fallback
env_new; PAIRED=0 run ""; chk not_paired_by_json 2 $?
has not_paired_by_json_text "not properly paired (properly_paired=false)" "$T/out"
env_new; JMODE=fail PAIRED=0 run ""; chk json_fail_text_fallback_refuses 2 $?
has text_fallback_said "using the text form" "$T/out"
env_new; JMODE=nokey run "" "" ""; chk json_nokey_text_fallback_ok 0 $?
env_new; JMODE=nokey PAIRED=0 run ""; chk json_nokey_text_not_paired 2 $?
env_new; JMODE=fail run "" "" ""; chk json_fail_text_fallback_ok 0 $?
env_new; ONETRUE=0 run ""; chk json_not_one_true 2 $?
# the text line "Not Paired" is printed for every group (C1): with a properly paired JSON it must not refuse
env_new; run "" "" ""; chk text_not_paired_line_is_not_evidence 0 $?
# neither source readable: refuse, change nothing
env_new; JMODE=fail PAIRED=0 run ""; chk neither_source_refuses 2 $?
hasnt neither_source_no_change "bputil -n\|kmutil" "$LOGF"

# 2d baked policy: '-n -k' for adopt, no typed retry branch
export ADOPT=1; env_new; run "" "" ""; chk adopt_happy 0 $?
has adopt_bputil_n_k "^bputil -n -k -v $VG" "$LOGF"
hasnt adopt_no_plain_n "^bputil -n -v" "$LOGF"
has adopt_branch_kexts "branch=kexts" "$(RES)"
env_new; : > "$T/e/st/permissive"; run "" "" ""; has adopt_runs_k_even_when_permissive "^bputil -n -k -v $VG" "$LOGF"
env_new; KMODE=kextalways run "" "" "retry-with-kexts"; chk adopt_kmutil_refusal_no_typed_branch 6 $?
[ "$(grep -c '^bputil -n -k' "$LOGF")" = 1 ] && ok adopt_k_not_repeated || bad adopt_k_not_repeated
hasnt adopt_no_retry_offer "Type retry-with-kexts" "$T/out"
has script_bakes_adopt "POLICY='-n -k'" "$S2"
# update keeps the baked policy and the test bake
python3 -I - "$SRC" "$SYS" "$T/old" "$VG" <<'PY'
import sys
sys.path.insert(0, sys.argv[1])
import step2gen as g
g.update(sys.argv[2], sys.argv[3], sys.argv[4], "26.3 (stub)", "26.3", out=lambda *_: None)
PY
has update_keeps_adopt_policy "POLICY='-n -k'" "$S2"
has update_keeps_test_bake "OB_TESTMODE=1" "$S2"
unset ADOPT
env_new; has script_bakes_plain "POLICY='-n'" "$S2"
hasnt plain_no_unfilled_placeholder "@OB_" "$S2"

# 2e knobs inert without the baked OB_TEST
export NOTEST=1; env_new; has production_bake_zero "OB_TESTMODE=0" "$S2"
run "" "" ""; chk knobs_inert_in_production 5 $?
has knobs_ignored_volroot "no unique System volume" "$T/out"
unset NOTEST
env_new; has test_bake_present "OB_TESTMODE=1" "$S2"

# 3 digests
env_new; printf 'Z' | dd of="$SYS/OpenBoot/openboot-nobx-kc.macho" bs=1 seek=100 conv=notrunc 2>/dev/null
run ""; chk md5_mismatch_exit3 3 $?
hasnt md5_mismatch_no_change "bputil -n\|kmutil" "$LOGF"
env_new; head -c 1000 "$T/new" > "$SYS/OpenBoot/openboot-nobx-kc.macho"; run ""; chk truncated_exit3 3 $?
# sha256: a wrong baked sha256 is caught only when openssl exists
python3 -I - "$SRC" "$SYS" <<'P'
import sys, re
sys.path.insert(0, sys.argv[1])
p = sys.argv[2] + "/Finish Installation.app/Contents/Resources/step2.sh"
s = open(p).read()
s = re.sub(r"OBJ_SHA256=[0-9a-f]{64}", "OBJ_SHA256=" + "0" * 64, s)
open(p, "w").write(s)
P
env_new; python3 -I - "$SRC" "$SYS" <<'P'
import sys, re
p = sys.argv[2] + "/Finish Installation.app/Contents/Resources/step2.sh"
s = open(p).read()
open(p, "w").write(re.sub(r"OBJ_SHA256=[0-9a-f]{64}", "OBJ_SHA256=" + "0" * 64, s))
P
OPENSSL=OB_HAVE=1 run ""; chk sha256_checked_when_openssl_present 3 $?
has sha256_message "sha256" "$T/out"
env_new; python3 -I - "$SYS" <<'P'
import sys, re
p = sys.argv[1] + "/Finish Installation.app/Contents/Resources/step2.sh"
s = open(p).read()
open(p, "w").write(re.sub(r"OBJ_SHA256=[0-9a-f]{64}", "OBJ_SHA256=" + "0" * 64, s))
P
run "" "" ""; chk sha256_skipped_without_openssl 0 $?
has md5_only_said "md5 only" "$T/out"
# a good sha256 passes with openssl present
env_new; OPENSSL=OB_HAVE=1 run "" "" ""; chk sha256_ok_with_openssl 0 $?
has sha256_in_check "md5 + sha256" "$T/out"

# 4 kmutil refuses naming the policy: the -k branch needs the typed word
env_new; KMODE=nokext run "" "" "retry-with-kexts" ""; chk kmutil_refuses_offers_k 0 $?
has k_branch_ran "^bputil -n -k -v $VG" "$LOGF"
[ "$(grep -c '^kmutil' "$LOGF")" = 2 ] && ok kmutil_twice || bad kmutil_twice
has k_branch_in_result "branch=kexts" "$(RES)"
env_new; KMODE=nokext run "" "" "yes please" ""; chk k_branch_needs_typed 6 $?
hasnt k_not_run_untyped "bputil -n -k" "$LOGF"
[ "$(grep -c '^kmutil' "$LOGF")" = 1 ] && ok kmutil_once_untyped || bad kmutil_once_untyped
env_new; KMODE=nokext run "" "" ""; chk k_branch_eof_not_taken 6 $?
hasnt k_not_run_on_eof "bputil -n -k" "$LOGF"
# other kmutil failures do not offer -k
env_new; KMODE=fail run "" "" "x"; chk kmutil_other_failure 6 $?
hasnt no_k_offer_on_other_failure "retry-with-kexts" "$T/out"
has failed_in_result "status=kmutil-failed" "$(RES)"

# 5 kmutil fails for good: rollback offered when there is one
env_new rb; KMODE=failnew run "" "" "x" "rollback" ""; chk kmutil_fail_offers_rollback 0 $?
has rollback_offered "Type rollback" "$T/out"
has rollback_post_check "POST-CHECK OK: .* carries the rollback object " "$T/out"
has rollback_branch_in_result "branch=rollback" "$(RES)"
has rollback_status_in_result "status=rollback-ok" "$(RES)"
has rollback_reboot_prompt "^reboot" "$LOGF"
[ ! -e "$SYS/.IAPhysicalMedia" ] && [ -e "$SYS/IAPhysicalMedia-disabled.plist" ] && ok rollback_marker_off || bad rollback_marker_off
[ ! -e "$SYS/System/Library/CoreServices/SystemVersion-disabled.plist" ] && [ -f "$SYS/System/Library/CoreServices/SystemVersion.plist" ] && ok rollback_systemversion_restored || bad rollback_systemversion_restored
has rollback_kmutil "^kmutil configure-boot -c $SYS/OpenBoot/rollback/openboot-nobx-kc.macho" "$LOGF"
has rollback_ok_in_result "rollback=ok" "$(RES)"
env_new rb; KMODE=failnew run "" "" "x" "no"; chk rollback_declined 6 $?
hasnt rollback_not_run "rollback/openboot" "$LOGF"
env_new; KMODE=fail run "" "" "x"; chk first_install_no_rollback 6 $?
has no_rollback_said "no rollback object" "$T/out"

# 6 coih mismatch and unknown installed object
env_new; COIH=FEDCBA9876543210 run "" "" ""; chk coih_mismatch_reports 7 $?
has coih_mismatch_text "COIH MISMATCH" "$T/out"
hasnt coih_mismatch_no_reboot "^reboot" "$LOGF"
env_new; { head -c 75 /dev/zero; cat "$T/other"; head -c 100 /dev/zero; } > "$T/e/kc/kernelcache.custom.0123456789ABCDEF"
run ""; chk unknown_installed_refused 5 $?
hasnt unknown_installed_no_change "bputil -n\|kmutil" "$LOGF"
env_new rb; { head -c 75 /dev/zero; cat "$T/old"; head -c 100 /dev/zero; } > "$T/e/kc/kernelcache.custom.0123456789ABCDEF"
run "" "" ""; chk known_installed_updates 0 $?
env_new; { head -c 75 /dev/zero; cat "$T/new"; head -c 100 /dev/zero; } > "$T/e/kc/kernelcache.custom.0123456789ABCDEF"
run "" ""; chk already_installed_skips_kmutil 0 $?
hasnt already_installed_no_kmutil "^kmutil" "$LOGF"

# 7 volume by group id, never by name
env_new; run "" "" ""; chk volume_found_by_vgid_not_name 0 $?
has volume_is_real "volume=$SYS\$" "$(RES)"
[ ! -e "$T/e/vols/OpenBoot/OpenBoot" ] && ok decoy_untouched || bad decoy_untouched
env_new; echo $OTHERVG > "$SYS/.group"; run ""; chk no_volume_for_vgid 5 $?
env_new; mkdir -p "$T/e/vols/second/System/Library/CoreServices"; echo $VG > "$T/e/vols/second/.group"; run ""; chk two_volumes_refused 5 $?
hasnt two_volumes_no_change "bputil -n\|kmutil" "$LOGF"

# 8 dry run: prints, writes nothing
env_new; DRY=1 run "" "" ""; chk dryrun_prints_only 0 $?
hasnt dryrun_no_bputil_n "bputil -n" "$LOGF"
hasnt dryrun_no_kmutil "^kmutil" "$LOGF"
[ ! -e "$(RES)" ] && ok dryrun_no_result_file || bad dryrun_no_result_file
has dryrun_says "OB_DRYRUN=1" "$T/out"
[ -e "$SYS/.IAPhysicalMedia" ] && ok dryrun_keeps_marker || bad dryrun_keeps_marker

# 9 no Enter at all: refused, nothing run
env_new; run; chk no_enter 4 $?
hasnt no_enter_no_change "bputil -n\|kmutil" "$LOGF"
# template refuses
SCRIPT="$ROOT/tools/obinstall/step2/step2.sh.in" run ""; chk template_refused 2 $?
SCRIPT=

# 10 bputil -n credential retry: fails once, user types retry, then ok
env_new; BPUTIL_FAIL=1 run "" "retry" "retry" "retry"; chk bputil_n_gives_up_after_three 6 $?
[ "$(grep -c '^bputil -n -v' "$LOGF")" = 3 ] && ok bputil_three_attempts || bad bputil_three_attempts
hasnt bputil_fail_no_kmutil "^kmutil" "$LOGF"

# 11 legacy kit never changes the boot policy
python3 -I "$SRC/step2gen.py" legacy --vgid $VG --volume "$T/lvol" --object "$T/new" --rollback old="$T/older" --out "$T/lk" > /dev/null; chk legacy_kit_made 0 $?
mkdir -p "$T/lvol" "$T/lkc"
{ head -c 75 /dev/zero; cat "$T/older"; head -c 100 /dev/zero; } > "$T/lkc/kernelcache.custom.0123456789ABCDEF"
: > "$LOGF"
env -i PATH="$T/bin" LOG="$LOGF" ST="$T/e/st" KCDIR="$T/lkc" OB_KCDIR_GLOB="$T/lkc" "$T/bin/sh" "$T/lk/obinstall/install.sh" > "$T/out" 2>&1 < <(echo)
chk legacy_install 0 $?
has legacy_kmutil "^kmutil" "$LOGF"
grep -Eq '^bputil -[nkcrza]' "$LOGF" && bad legacy_never_calls_bputil_change "$(grep '^bputil' "$LOGF")" || ok legacy_never_calls_bputil_change
# a legacy kit refuses an object without a slot
python3 -I - "$T" <<'P'
import sys
t = sys.argv[1]
b = bytearray(open(t + "/new", "rb").read()); b[41648128 + 16384:41648128 + 16392] = bytes(8)
open(t + "/noslot", "wb").write(b)
P
python3 -I "$SRC/step2gen.py" legacy --vgid $VG --volume "$T/lvol" --object "$T/noslot" --rollback old="$T/old" --out "$T/lk2" > /dev/null 2>&1
rc=$?; [ $rc -ne 0 ] && ok legacy_refuses_noslot_object || bad legacy_refuses_noslot_object "rc $rc"
# and the kit's own install.sh refuses it at run time even when it was made by mkkit directly
python3 -I "$ROOT/tools/install/mkkit.py" --object "$T/noslot" --rollback old="$T/old" --require-slot --vgid $VG --volume "$T/lvol" --out "$T/lk3" > /dev/null 2>&1
{ head -c 75 /dev/zero; cat "$T/old"; head -c 100 /dev/zero; } > "$T/lkc/kernelcache.custom.0123456789ABCDEF"
env -i PATH="$T/bin" LOG="$LOGF" ST="$T/e/st" KCDIR="$T/lkc" OB_KCDIR_GLOB="$T/lkc" "$T/bin/sh" "$T/lk3/obinstall/install.sh" > "$T/out" 2>&1 < <(echo)
chk legacy_install_refuses_noslot 3 $?

[ $fail = 0 ] && echo "test_step2: PASS" || { echo "test_step2: FAIL"; exit 1; }
