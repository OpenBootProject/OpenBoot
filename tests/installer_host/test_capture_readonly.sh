#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# capture.sh under a fake PATH: every external argv must be on the read-only allow-list.
set -u
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
S=$ROOT/tools/obinstall/capture.sh
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
mkdir -p "$T/bin" "$T/pb/GRP-1/restore" "$T/pb/GRP-1/boot/h/System/Library/Caches/com.apple.kernelcaches" "$T/isc"
for t in sh bash grep sed sort tr cut awk dirname mkdir basename; do ln -s "$(command -v $t)" "$T/bin/$t"; done
for t in diskutil bputil kmutil nvram ioreg md5 ls; do
    cat > "$T/bin/$t" <<'X'
#!/bin/sh
n=$(basename "$0")
echo "$n $*" >> "$LOG"
case "$n $*" in
  "diskutil apfs list -plist") printf '<key>APFSVolumeGroupID</key>\n<string>GRP-1</string>\n' ;;
  "nvram -p") printf 'ob-x\t1\nother\t2\nboot-volume\tv\n' ;;
  "md5 -q "*) echo d41d8cd98f00b204e9800998ecf8427e ;;
  "ls "*) /bin/ls "$@" ;;
esac
exit 0
X
    chmod +x "$T/bin/$t"
done
echo '<plist>sv</plist>' > "$T/pb/GRP-1/restore/SystemVersion.plist"
echo obj > "$T/pb/GRP-1/boot/h/System/Library/Caches/com.apple.kernelcaches/kernelcache.custom.x"
export LOG=$T/log; : > "$LOG"
env -i PATH="$T/bin" LOG="$LOG" OB_PREBOOT="$T/pb" OB_ISCPREBOOT="$T/isc" "$T/bin/sh" "$S" "$T/out" > "$T/stdout" 2>&1
rc=$?
fail=0
[ $rc = 0 ] || { echo "FAIL rc $rc"; cat "$T/stdout"; fail=1; }
allow='^(diskutil list -plist|diskutil apfs list -plist|diskutil info -plist disk0|bputil -d -v [A-Za-z0-9-]+|bputil -h|kmutil help configure-boot|nvram -p|ioreg -p IODeviceTree -l -n chosen|ioreg -r -c IONVMeController -l|md5 -q .+|ls .*)$'
deny='addPartition|resize|erase|delete|bless|configure-boot -c|bputil -[ngc]|nvram [^-]'
while IFS= read -r l; do
    echo "$l" | grep -Eq "$allow" || { echo "FAIL not allowed: $l"; fail=1; }
    echo "$l" | grep -Eq "$deny" && { echo "FAIL denied: $l"; fail=1; }
done < "$LOG"
[ -s "$LOG" ] || { echo "FAIL no commands logged"; fail=1; }
for f in diskutil-list.plist bputil-h.txt nvram-p.txt bputil-d-GRP-1.txt installed-object.txt group-GRP-1-SystemVersion.plist; do
    [ -e "$T/out/$f" ] || { echo "FAIL missing $f"; fail=1; }
done
grep -q '^ob-x' "$T/out/nvram-p.txt" && ! grep -q '^other' "$T/out/nvram-p.txt" || { echo "FAIL nvram filter"; fail=1; }
grep -q 'kernelcache.custom.x' "$T/out/installed-object.txt" || { echo "FAIL installed-object"; fail=1; }
grep -q 'capture manifest' "$T/stdout" || { echo "FAIL manifest"; fail=1; }
[ $fail = 0 ] && echo "test_capture_readonly: PASS" || echo "test_capture_readonly: FAIL"
exit $fail
