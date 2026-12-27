#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# The generated kit's install.sh and rollback scripts under a 1TR-like PATH (real md5, fake bputil/kmutil/diskutil): classification of the installed object before
# anything is touched, backup, install, post-check, rollback. No real tool is reached.
set -u
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
mkdir -p "$T/bin" "$T/vol" "$T/kcdir"
for t in sh bash cat grep tr cut awk wc dirname head sed ls dd mkdir cp mv rm sync; do ln -s "$(command -v $t)" "$T/bin/$t"; done
printf '#!/bin/sh\n[ "$1" = "-q" ] && shift\nif [ $# -gt 0 ]; then exec md5sum "$1" | cut -d" " -f1; else exec md5sum | cut -d" " -f1; fi\n' > "$T/bin/md5"
printf '#!/bin/sh\necho "Paired: yes"; echo "one true recoveryOS"; echo "coih: 0123456789ABCDEF"\n' > "$T/bin/bputil"
printf '#!/bin/sh\nexit 0\n' > "$T/bin/diskutil"
# kmutil configure-boot -c <obj> -v <vol>: the installed file becomes wrapper + obj + trailer
cat > "$T/bin/kmutil" <<'X'
#!/bin/sh
echo "kmutil $*" >> "$LOG"
[ -z "$KMUTIL_FAIL" ] || exit 1
{ head -c 75 /dev/zero; cat "$3"; head -c 100 /dev/zero; } > "$KCDIR/kernelcache.custom.0123456789ABCDEF"
X
chmod +x "$T/bin/md5" "$T/bin/bputil" "$T/bin/diskutil" "$T/bin/kmutil"
python3 -I - "$T" <<'P'
import sys
t = sys.argv[1]
N = 50331648
def obj(name, tag, pkg=False, slot=False):
    b = bytearray(N); b[:len(tag)] = tag; b[30000000:30000012] = b"nvme: build "
    if pkg: b[41648128:41648136] = b"OBFDPKG1"
    if slot: b[41648128 + 16384:41648128 + 16392] = b"OBSLOT01"
    open(t + "/" + name, "wb").write(b)
obj("new", b"new", True, True); obj("old", b"old"); obj("older", b"older"); obj("noslot", b"noslot", True)
P
VG=11111111-2222-3333-4444-555555555555
python3 -I "$ROOT/tools/install/mkkit.py" --object "$T/new" --rollback old="$T/old" --rollback older="$T/older" --require-slot --vgid $VG --volume "$T/vol" --out "$T/k" > /dev/null || { echo "FAIL mkkit"; exit 1; }
python3 -I "$ROOT/tools/install/mkkit.py" --object "$T/noslot" --rollback old="$T/old" --vgid $VG --volume "$T/vol" --out "$T/k2" > /dev/null || { echo "FAIL mkkit2"; exit 1; }
K=$T/k/obinstall
fail=0
chk() { if [ "$2" != "$3" ]; then echo "FAIL $1: rc $3, want $2"; sed 's/^/    /' "$T/out"; fail=1; else echo "ok $1"; fi; }
run() { : > "$T/log"; env -i PATH="$T/bin" LOG="$T/log" KCDIR="$T/kcdir" OB_KCDIR_GLOB="$T/kcdir" KMUTIL_FAIL="${KMUTIL_FAIL:-}" OB_VOLUME="$T/vol" ${DRY:+OB_DRYRUN=1} ${SKIP:+OB_SKIP_INSTALLED_CHECK=1} "$T/bin/sh" "$@" > "$T/out" 2>&1 < <(echo); }
inst() { { head -c 75 /dev/zero; cat "$T/$1"; head -c 100 /dev/zero; } > "$T/kcdir/kernelcache.custom.0123456789ABCDEF"; }
# 1 installed = known rollback object: dry run touches nothing, writes no backup
inst old; DRY=1 run "$K/install.sh"; chk dry_known 0 $?
grep -q '^kmutil' "$T/log" && { echo "FAIL dry ran kmutil"; fail=1; }
[ -e "$T/k/obinstall-backup" ] && [ -n "$(ls -A "$T/k/obinstall-backup" 2>/dev/null)" ] && { echo "FAIL dry wrote a backup"; fail=1; }
# 2 real install: backup verified, kmutil, post-check
run "$K/install.sh"; chk install 0 $?
grep -q "POST-CHECK OK" "$T/out" || { echo "FAIL no post-check"; fail=1; }
grep -q '^kmutil configure-boot -c' "$T/log" || { echo "FAIL no kmutil"; fail=1; }
cmp -s "$T/k/obinstall-backup/kernelcache.custom.0123456789ABCDEF.old.im4p" <({ head -c 75 /dev/zero; cat "$T/old"; head -c 100 /dev/zero; }) || { echo "FAIL backup differs"; fail=1; }
# 3 repeat: already installed, no kmutil
run "$K/install.sh"; chk already 0 $?
grep -q '^kmutil' "$T/log" && { echo "FAIL repeat ran kmutil"; fail=1; }
# 4 unknown installed object: refused before anything
head -c 200000000 /dev/zero | head -c 50331750 > "$T/unknown.im4p"; cp "$T/unknown.im4p" "$T/kcdir/kernelcache.custom.0123456789ABCDEF"
run "$K/install.sh"; chk unknown_refused 5 $?
grep -q '^kmutil' "$T/log" && { echo "FAIL unknown ran kmutil"; fail=1; }
# 5 not an im4p
echo x > "$T/kcdir/kernelcache.custom.0123456789ABCDEF"; run "$K/install.sh"; chk notim4p_refused 5 $?
# 6 no installed file: refused; the knob skips the check
rm -f "$T/kcdir"/kernelcache.custom.*; run "$K/install.sh"; chk none_refused 5 $?
SKIP=1 DRY=1 run "$K/install.sh"; chk skip_knob 0 $?
# 7 kmutil failure
inst old; KMUTIL_FAIL=1 run "$K/install.sh"; chk kmutil_fail 1 $?
# 8 own object checks: wrong md5, missing slot (kit 1 requires one, kit 2 does not)
cp "$K/openboot-nobx-kc.macho" "$T/good"; printf 'Z' | dd of="$K/openboot-nobx-kc.macho" bs=1 seek=100 conv=notrunc 2>/dev/null
inst old; run "$K/install.sh"; chk badmd5 3 $?; cp "$T/good" "$K/openboot-nobx-kc.macho"
python3 -I - "$T" <<'P'
import sys, hashlib, re
k = sys.argv[1] + "/k/obinstall"
b = bytearray(open(k + "/openboot-nobx-kc.macho", "rb").read()); b[41648128 + 16384:41648128 + 16392] = bytes(8)
open(k + "/openboot-nobx-kc.macho", "wb").write(b)
m = hashlib.md5(b).hexdigest()
s = open(k + "/MD5SUMS").read().splitlines(); s[0] = m + "  openboot-nobx-kc.macho"
open(k + "/MD5SUMS", "w").write("\n".join(s) + "\n")
c = open(k + "/ob-common.sh").read()
open(k + "/ob-common.sh", "w").write(re.sub(r"OB_NEW_MD5=\S+", "OB_NEW_MD5=" + m, c))
P
inst old; run "$K/install.sh"; chk noslot_refused 3 $?
grep -q OBSLOT01 "$K/install.sh" && ! grep -q OBSLOT01 "$T/k2/obinstall/install.sh" || { echo "FAIL slot check only with --require-slot"; fail=1; }
# 8b a lab image in the kit's place, with every checksum made to fit: the last step refuses it, nothing is installed
python3 -I - "$T" <<'P'
import sys, hashlib, re
k = sys.argv[1] + "/k/obinstall"
b = bytearray(open(sys.argv[1] + "/good", "rb").read()); b[31000000:31000015] = b"ob-lab-image: 1"
open(k + "/openboot-nobx-kc.macho", "wb").write(b)
m = hashlib.md5(b).hexdigest()
s = open(k + "/MD5SUMS").read().splitlines(); s[0] = m + "  openboot-nobx-kc.macho"
open(k + "/MD5SUMS", "w").write("\n".join(s) + "\n")
c = open(k + "/ob-common.sh").read()
open(k + "/ob-common.sh", "w").write(re.sub(r"OB_NEW_MD5=\S+", "OB_NEW_MD5=" + m, c))
P
inst old; run "$K/install.sh"; chk lab_refused 3 $?
grep -q '^kmutil' "$T/log" && { echo "FAIL a lab image went to kmutil"; fail=1; }
# 9 rollback: installs the older object and checks the payload
cp "$T/good" "$K/openboot-nobx-kc.macho"; inst new
run "$K/rollback.sh"; chk rollback 0 $?
grep -q "ROLLBACK CHECK OK" "$T/out" || { echo "FAIL no rollback check"; fail=1; }
run "$K/rollback-older.sh"; chk rollback_older 0 $?
# 10 placeholders never leak
grep -l '@OB_' "$K"/*.sh && { echo "FAIL placeholder left"; fail=1; }
[ $fail = 0 ] && echo "test_kit_install: PASS" || { echo "test_kit_install: FAIL"; exit 1; }
