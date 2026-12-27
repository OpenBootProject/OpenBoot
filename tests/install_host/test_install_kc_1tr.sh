#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# install-kc.sh under a 1TR-like PATH: only md5 (real), fake bputil/kmutil. No real tool is reached.
set -u
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
S=$ROOT/tools/install/kc/install-kc.sh
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
mkdir -p "$T/bin" "$T/vol"
# 1TR-emulated PATH: coreutils-only subset linked in, no sha tools
for t in sh bash cat grep tr cut awk wc dirname head sed ls; do ln -s "$(command -v $t)" "$T/bin/$t"; done
cat > "$T/bin/md5" <<'X'
#!/bin/sh
[ "$1" = "-q" ] && shift
exec md5sum "$1" | cut -d' ' -f1
X
cat > "$T/bin/bputil" <<'X'
#!/bin/sh
echo "bputil $*" >> "$LOG"
case "$BPUTIL_MODE" in
  ok) echo "Paired: yes"; echo "one true recoveryOS"; echo "coih: 0123" ;;
  notpaired) echo "Not Paired"; echo "one true recoveryOS" ;;
esac
X
cat > "$T/bin/kmutil" <<'X'
#!/bin/sh
echo "kmutil $*" >> "$LOG"
X
chmod +x "$T/bin/md5" "$T/bin/bputil" "$T/bin/kmutil"
mkobj() { head -c 50331648 /dev/zero > "$T/$1"; [ -z "$2" ] || printf "$2" | dd of="$T/$1" bs=1 seek=${3:-30000000} conv=notrunc 2>/dev/null; }
mkobj obj 'nvme: build NO_WRITE=1\0'
SUM=$(md5sum "$T/obj" | cut -d' ' -f1)
export LOG=$T/log OB_VGID=11111111-2222-3333-4444-555555555555 OB_VOLUME=$T/vol
fail=0
chk() { # name expected_rc actual_rc
  if [ "$2" != "$3" ]; then echo "FAIL $1: rc $3, want $2"; fail=1; else echo "ok $1"; fi
}
run() { : > "$LOG"; env -i PATH="$T/bin" LOG="$LOG" OB_VGID="$OB_VGID" OB_VOLUME="$OB_VOLUME" BPUTIL_MODE="$MODE" ${DRY:+OB_DRYRUN=1} "$T/bin/sh" "$S" "$@" > "$T/out" 2>&1; }

MODE=ok DRY=1 run "$T/obj" "$SUM" < <(echo)
chk dryrun 0 $?
grep -q "kmutil configure-boot -c \"$T/obj\" -v $T/vol" "$T/out" || { echo "FAIL dryrun line"; fail=1; }
grep -q '^kmutil' "$LOG" && { echo "FAIL dryrun ran kmutil"; fail=1; }

MODE=ok DRY= run "$T/obj" "$SUM" < <(echo)
chk real 0 $?
grep -q "^kmutil configure-boot -c $T/obj -v $T/vol" "$LOG" || { echo "FAIL kmutil argv"; fail=1; }

MODE=ok DRY=1 run "$T/obj" 00000000000000000000000000000000 < <(echo)
chk badmd5 3 $?

MODE=notpaired DRY=1 run "$T/obj" "$SUM" < <(echo)
chk notpaired 2 $?

MODE=ok DRY=1 run "$T/obj" "$SUM" < /dev/null
chk noenter 4 $?

head -c 100 /dev/zero > "$T/small"
MODE=ok DRY=1 run "$T/small" "$(md5sum "$T/small" | cut -d' ' -f1)" < <(echo)
chk badsize 3 $?

# the last step before the disk: a lab image is refused although its checksum is right, and so is an object in which not even the banner of every image is found
for w in "lab nvme:\ build\ NO_WRITE=1\\0ob-lab-image:\ 1\\0" "blind text"; do
    n=${w%% *}; eval "x=${w#* }"; mkobj "$n" "$x"
    MODE=ok DRY= run "$T/$n" "$(md5sum "$T/$n" | cut -d' ' -f1)" < <(echo)
    chk "${n}_refused" 3 $?
    grep -q '^kmutil' "$LOG" && { echo "FAIL $n: kmutil ran"; fail=1; }
done
grep -q 'REFUSED: .*cannot be checked' "$T/out" || { echo "FAIL blind: $(cat "$T/out")"; fail=1; }
MODE=ok DRY=1 run "$T/lab" "$(md5sum "$T/lab" | cut -d' ' -f1)" < <(echo); grep -q 'REFUSED: .*lab image' "$T/out" || { echo "FAIL lab: $(cat "$T/out")"; fail=1; }
# a grep that fails is no proof that there is no marker
printf '#!/bin/sh\ncase "$*" in *-acF*) exit 2 ;; esac\nexec %s "$@"\n' "$(command -v grep)" > "$T/grep.bad"; chmod +x "$T/grep.bad"; mv "$T/bin/grep" "$T/grep.good"; cp "$T/grep.bad" "$T/bin/grep"
MODE=ok DRY= run "$T/obj" "$SUM" < <(echo); chk grep_fails_refused 3 $?; grep -q '^kmutil' "$LOG" && { echo "FAIL broken grep: kmutil ran"; fail=1; }
rm "$T/bin/grep"; mv "$T/grep.good" "$T/bin/grep"

# the repo template (placeholders) must refuse
env -i PATH="$T/bin" BPUTIL_MODE=ok LOG="$LOG" "$T/bin/sh" "$S" "$T/obj" "$SUM" < <(echo) > "$T/out" 2>&1
chk template_refused 2 $?
[ $fail = 0 ] && echo "test_install_kc_1tr: PASS" || { echo "test_install_kc_1tr: FAIL"; exit 1; }
