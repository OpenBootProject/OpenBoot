#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# obnvram (tools/macos/obnvram): show reads only our GUID's ob-* lines, set/clear-fail/reset run exactly `sudo nvram GUID:ob-*`, a value outside
# Am1.2's table is refused before nvram runs, `set default internal` needs exactly one matching EFI partition, and no call names an Apple variable.
# The tools are stubs in a temp PATH that log their arguments; nothing here touches a real NVRAM.
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
OBN=$HERE/../../tools/macos/obnvram
SRC=$HERE/../../openboot/src
GUID=FD403708-AA82-4678-8ABD-058176114E5A
ESP=184DEB02-559C-4FF4-9451-DC8E645CAD76
T=$(mktemp -d) && [ -d "$T" ] || { echo "test_obnvram: FAIL mktemp"; exit 1; }
trap 'rm -rf "$T"' EXIT
fails=0
fail() { echo "test_obnvram: FAIL $1"; fails=$((fails + 1)); }

mkdir "$T/bin"
cat > "$T/bin/nvram" << 'EOF'
#!/bin/sh
echo "nvram $*" >> "$STUB_LOG"
if [ "$1" = "-p" ]; then
  [ "${STUB_NVRAM_PFAIL:-0}" = 1 ] && { echo "nvram: simulated failure" >&2; exit 1; }
  cat "$STUB_NVRAM_P"
  exit 0
fi
exit "${STUB_NVRAM_WRC:-0}"
EOF
cat > "$T/bin/sudo" << 'EOF'
#!/bin/sh
echo "sudo $*" >> "$STUB_LOG"
exec "$@"
EOF
# diskutil list -plist ... names disk0 and its slices; info -plist <id> prints $STUB_DISK/<id>.plist
cat > "$T/bin/diskutil" << 'EOF'
#!/bin/sh
echo "diskutil $*" >> "$STUB_LOG"
case "$1" in
list) cat "$STUB_DISK/list.plist" ;;
info) for a in "$@"; do id=$a; done; cat "$STUB_DISK/$id.plist" ;;
esac
exit 0
EOF
chmod +x "$T/bin/nvram" "$T/bin/sudo" "$T/bin/diskutil"

export STUB_LOG=$T/log STUB_NVRAM_P=$T/nvram-p STUB_DISK=$T/disk
mkdir "$T/disk"
# a synthetic nvram -p: two of ours, one Apple's, one of another vendor's GUID with an ob- name (not ours: must not show)
printf '%s\t%s\n' \
  "7C436110-AB2A-4BBB-A880-FE41995C9F82:boot-args" "synthetic-boot-args" \
  "$GUID:ob-autoboot" "1" \
  "$GUID:ob-default" "esp:$ESP" \
  "4D1EDE05-38C7-4A6A-9CC6-4BCCA8B38C14:ob-autoboot" "0" \
  "boot-volume" "synthetic-boot-volume" > "$STUB_NVRAM_P"

run() { : > "$STUB_LOG"; out=$(PATH="$T/bin:/usr/bin:/bin" "$@" 2>&1); rc=$?; }
count() { grep -c -x -F -- "$1" "$STUB_LOG"; }

# show: our four names, present ones with their value, absent ones marked, nothing of Apple's or of another GUID
run sh "$OBN" show
want="ob-autoboot=1
ob-default=esp:$ESP
ob-timeout=<absent>
ob-lastfail=<absent>"
[ $rc -eq 0 ] && [ "$out" = "$want" ] || fail "show rc=$rc: $out"
[ "$(count 'sudo nvram -p')" -eq 0 ] || fail "show used sudo"

# set autoboot on: exactly one nvram call, then show
run sh "$OBN" set autoboot on
[ $rc -eq 0 ] && [ "$(count "sudo nvram $GUID:ob-autoboot=1")" -eq 1 ] && [ "$(count "nvram $GUID:ob-autoboot=1")" -eq 1 ] \
  && [ "$(grep -c -E '^nvram [^-]' "$STUB_LOG")" -eq 1 ] && tail -1 "$STUB_LOG" | grep -q -x 'nvram -p' || fail "set autoboot on rc=$rc: $(cat "$STUB_LOG")"
run sh "$OBN" set autoboot off
[ $rc -eq 0 ] && [ "$(count "nvram $GUID:ob-autoboot=0")" -eq 1 ] || fail "set autoboot off rc=$rc"

# values outside Am1.2's table: status 2 and no nvram call at all
for bad in "autoboot maybe" "autoboot" "autoboot on extra" "default 184DEB02-559C-4FF4-9451-F887FD55473" "default 184DEB02-559C-4FF4-9451-F887FD55473G" \
           "timeout 31" "timeout -1" "timeout 05" "timeout 1.5" "timeout" "timeout 99999999999999999999" "bogus x" "lastfail E2:1"; do
  # shellcheck disable=SC2086
  run sh "$OBN" set $bad
  [ $rc -eq 2 ] && [ ! -s "$STUB_LOG" ] || fail "set $bad rc=$rc log=$(cat "$STUB_LOG")"
done
run sh "$OBN"
[ $rc -eq 2 ] && [ ! -s "$STUB_LOG" ] || fail "no command rc=$rc"
run sh "$OBN" frobnicate
[ $rc -eq 2 ] && [ ! -s "$STUB_LOG" ] || fail "unknown command rc=$rc"

# set timeout, default by GUID (either case read, upper case written), default macos
run sh "$OBN" set timeout 30
[ $rc -eq 0 ] && [ "$(count "nvram $GUID:ob-timeout=30")" -eq 1 ] || fail "set timeout 30 rc=$rc"
run sh "$OBN" set timeout 0
[ $rc -eq 0 ] && [ "$(count "nvram $GUID:ob-timeout=0")" -eq 1 ] || fail "set timeout 0 rc=$rc"
run sh "$OBN" set default 184deb02-559c-4ff4-9451-dc8e645cad76
[ $rc -eq 0 ] && [ "$(count "nvram $GUID:ob-default=esp:$ESP")" -eq 1 ] || fail "set default <guid> rc=$rc"
run sh "$OBN" set default 'esp:184deb02-559c-4ff4-9451-dc8e645cad76:\EFI\debian\grubaa64.efi'
[ $rc -eq 0 ] && [ "$(count "nvram $GUID:ob-default=esp:$ESP:\\EFI\\debian\\grubaa64.efi")" -eq 1 ] || fail "set default esp:<guid>:<loader> rc=$rc: $out"
# one path limit on both sides: obnvram's number is the header's, 86 characters pass and 87 do not
hdr=$(sed -n 's/^#define OPENBOOT_LOADER_PATH_CHARS[[:space:]]*\([0-9]*\)U.*/\1/p' "$HERE/../../uefi/OpenBootPkg/Include/OpenBootLoaderPath.h")
obn=$(sed -n 's/^OB_LOADER_PATH_CHARS=\([0-9]*\).*/\1/p' "$OBN")
[ -n "$hdr" ] && [ "$hdr" = "$obn" ] && [ "$hdr" -eq 86 ] || fail "loader path limit: header '$hdr', obnvram '$obn'"
pad() { printf '%*s' "$1" '' | tr ' ' a; }
p86="\\EFI\\$(pad 77).efi"   # 1 + 3 + 1 + 77 + 4 = 86
p87="\\EFI\\$(pad 78).efi"
[ ${#p86} -eq 86 ] && [ ${#p87} -eq 87 ] || fail "test paths are $((${#p86})) and $((${#p87})) characters"
run sh "$OBN" set default "esp:184deb02-559c-4ff4-9451-dc8e645cad76:$p86"
[ $rc -eq 0 ] || fail "set default refused a loader path of 86 characters: $out"
run sh "$OBN" set default "esp:184deb02-559c-4ff4-9451-dc8e645cad76:$p87"
[ $rc -ne 0 ] || fail "set default accepted a loader path of 87 characters"
for badpath in '\EFI\..\x.efi' 'EFI\x.efi' '\EFI\x.exe' '\EFI\\x.efi' '/EFI/x.efi' '\EFI\a:b.efi' '\.efi'; do
  run sh "$OBN" set default "esp:184deb02-559c-4ff4-9451-dc8e645cad76:$badpath"
  [ $rc -ne 0 ] || fail "set default accepted the loader path $badpath"
done
run sh "$OBN" set default macos
[ $rc -eq 0 ] && [ "$(count "nvram $GUID:ob-default=macos")" -eq 1 ] || fail "set default macos rc=$rc"

# clear-fail deletes ob-lastfail only
run sh "$OBN" clear-fail
[ $rc -eq 0 ] && [ "$(count "sudo nvram -d $GUID:ob-lastfail")" -eq 1 ] && [ "$(grep -c '^nvram -d' "$STUB_LOG")" -eq 1 ] || fail "clear-fail rc=$rc: $(cat "$STUB_LOG")"

# reset deletes exactly the ob-* names of our GUID that are present (an unknown ob- name too), never an Apple or another GUID's variable
printf '%s\t%s\n' \
  "7C436110-AB2A-4BBB-A880-FE41995C9F82:boot-args" "synthetic" \
  "$GUID:ob-autoboot" "1" \
  "$GUID:ob-probe" "1" \
  "4D1EDE05-38C7-4A6A-9CC6-4BCCA8B38C14:ob-autoboot" "0" \
  "boot-volume" "synthetic" > "$STUB_NVRAM_P"
run sh "$OBN" reset
dels=$(grep '^nvram -d' "$STUB_LOG" | sort | tr '\n' ' ')
[ $rc -eq 0 ] && [ "$dels" = "nvram -d $GUID:ob-autoboot nvram -d $GUID:ob-probe " ] || fail "reset rc=$rc dels=$dels"

# a present name nv_run refuses (not lower-case ob-...) is never deleted: reset reports failure and calls nvram -d only for the clean names
printf '%s\t%s\n' "$GUID:ob-autoboot" "1" "$GUID:ob-Weird" "1" > "$STUB_NVRAM_P"
run sh "$OBN" reset
dels=$(grep '^nvram -d' "$STUB_LOG" | tr '\n' ' ')
[ $rc -ne 0 ] && [ "$dels" = "nvram -d $GUID:ob-autoboot " ] || fail "reset with a refused name rc=$rc dels=$dels"

# review I2: a failing `nvram -p` is an error, never an all-<absent> "all clear"; reset deletes nothing and fails
printf '%s\t%s\n' "$GUID:ob-autoboot" "1" > "$STUB_NVRAM_P"
STUB_NVRAM_PFAIL=1; export STUB_NVRAM_PFAIL
run sh "$OBN" show
[ $rc -ne 0 ] && ! printf '%s' "$out" | grep -q '<absent>' || fail "show with failing nvram -p rc=$rc: $out"
run sh "$OBN" reset
[ $rc -ne 0 ] && ! grep -q '^nvram -d' "$STUB_LOG" && ! printf '%s' "$out" | grep -q '<absent>' || fail "reset with failing nvram -p rc=$rc dels=$(grep '^nvram -d' "$STUB_LOG")"
run sh "$OBN" set autoboot on
[ $rc -ne 0 ] && ! printf '%s' "$out" | grep -q '<absent>' || fail "set with failing nvram -p must not print absent rc=$rc: $out"
STUB_NVRAM_PFAIL=0

# a failing nvram write: rc propagated, no show afterwards
STUB_NVRAM_WRC=7; export STUB_NVRAM_WRC
run sh "$OBN" set autoboot on
[ $rc -eq 7 ] && ! grep -q '^nvram -p' "$STUB_LOG" || fail "failing write rc=$rc log=$(cat "$STUB_LOG")"
STUB_NVRAM_WRC=0

# review minors: lower-case GUID in nvram -p still matches, a tab-less line and an empty value do not break show, backslashes in a value stay as they are
printf '%s\t%s\n' "$(printf '%s' "$GUID" | tr A-F a-f):ob-autoboot" '1' "$GUID:ob-timeout" '' "$GUID:ob-default" 'a\nb\tc' > "$STUB_NVRAM_P"
printf '%s\n' "$GUID:ob-lastfail" >> "$STUB_NVRAM_P"
run sh "$OBN" show
want='ob-autoboot=1
ob-default=a\nb\tc
ob-timeout=
ob-lastfail='
[ $rc -eq 0 ] && [ "$out" = "$want" ] || fail "show lower-case/tabless/backslash rc=$rc: $out"

# set default internal: partition lists
mk_info() { # id content uuid internal(true|false)
  printf '<?xml version="1.0"?>\n<plist version="1.0">\n<dict>\n\t<key>Content</key>\n\t<string>%s</string>\n\t<key>DeviceIdentifier</key>\n\t<string>%s</string>\n\t<key>DiskUUID</key>\n\t<string>%s</string>\n\t<key>Internal</key>\n\t<%s/>\n</dict>\n</plist>\n' "$2" "$1" "$3" "$4" > "$STUB_DISK/$1.plist"
}
mk_list() { # ids...
  { printf '<?xml version="1.0"?>\n<plist version="1.0">\n<dict>\n\t<key>AllDisks</key>\n\t<array>\n\t\t<string>disk0</string>\n'
    for i in "$@"; do printf '\t\t<string>%s</string>\n' "$i"; done
    printf '\t</array>\n</dict>\n</plist>\n'; } > "$STUB_DISK/list.plist"
}
OTHER=BAB9289A-A74D-4F42-BD34-5A878BC9F59F
mk_list disk0s1 disk0s2 disk0s3
mk_info disk0s1 Apple_APFS_ISC 1308DB47-05B0-4C81-AC52-0000000000AA true
mk_info disk0s2 EFI "$ESP" true
mk_info disk0s3 Microsoft_Basic_Data EC97BBA7-1960-41A8-99DF-06694926396F true
# the partition list is read, not guessed: the nvram -p stub still has the reset fixture, irrelevant here
run sh "$OBN" set default internal
[ $rc -eq 0 ] && [ "$(count "nvram $GUID:ob-default=esp:$ESP")" -eq 1 ] || fail "internal one candidate rc=$rc: $out"

# two EFI candidates with the window's GUID: refused, nvram never called with a write
mk_list disk0s1 disk0s2 disk0s3 disk0s4
mk_info disk0s4 EFI "$ESP" true
run sh "$OBN" set default internal
[ $rc -eq 1 ] && ! grep -q '^nvram [^-]' "$STUB_LOG" && ! grep -q '^nvram -d' "$STUB_LOG" || fail "internal two candidates rc=$rc: $(cat "$STUB_LOG")"
# none: the window's GUID is on a non-EFI partition, or on an external disk, or absent
mk_list disk0s1 disk0s2
mk_info disk0s2 Microsoft_Basic_Data "$ESP" true
run sh "$OBN" set default internal
[ $rc -eq 1 ] && ! grep -q '^nvram [^-]' "$STUB_LOG" || fail "internal not EFI rc=$rc"
mk_info disk0s2 EFI "$ESP" false
run sh "$OBN" set default internal
[ $rc -eq 1 ] && ! grep -q '^nvram [^-]' "$STUB_LOG" || fail "internal external disk rc=$rc"
mk_info disk0s2 EFI "$OTHER" true
run sh "$OBN" set default internal
[ $rc -eq 1 ] && ! grep -q '^nvram [^-]' "$STUB_LOG" || fail "internal other GUID rc=$rc"

# review I1: a real list plist names a partition in AllDisks and again under AllDisksAndPartitions/Partitions: still one partition
{ printf '<?xml version="1.0"?>\n<plist version="1.0">\n<dict>\n\t<key>AllDisks</key>\n\t<array>\n\t\t<string>disk0</string>\n\t\t<string>disk0s1</string>\n\t\t<string>disk0s2</string>\n\t\t<string>disk0s3</string>\n\t</array>\n'
  printf '\t<key>AllDisksAndPartitions</key>\n\t<array>\n\t\t<dict>\n\t\t\t<key>DeviceIdentifier</key>\n\t\t\t<string>disk0</string>\n\t\t\t<key>Partitions</key>\n\t\t\t<array>\n'
  for i in disk0s1 disk0s2 disk0s3; do printf '\t\t\t\t<dict>\n\t\t\t\t\t<key>DeviceIdentifier</key>\n\t\t\t\t\t<string>%s</string>\n\t\t\t\t</dict>\n' "$i"; done
  printf '\t\t\t</array>\n\t\t</dict>\n\t</array>\n</dict>\n</plist>\n'; } > "$STUB_DISK/list.plist"
mk_info disk0s2 EFI "$ESP" true
printf '%s\t%s\n' "$GUID:ob-autoboot" "1" > "$STUB_NVRAM_P"
run sh "$OBN" set default internal
[ $rc -eq 0 ] && [ "$(count "nvram $GUID:ob-default=esp:$ESP")" -eq 1 ] || fail "internal with repeated ids rc=$rc: $out"

# apple-accept: show and clear touch only ob-apple-accept of our GUID
ACC=4F4241434331$(printf '%0*d' 96 0)
printf '%s\t%s\n' "$GUID:ob-autoboot" "1" "$GUID:ob-apple-accept" "$ACC" "4D1EDE05-38C7-4A6A-9CC6-4BCCA8B38C14:ob-apple-accept" "other" > "$STUB_NVRAM_P"
run sh "$OBN" show apple-accept
[ $rc -eq 0 ] && [ "$out" = "ob-apple-accept=$ACC" ] || fail "show apple-accept rc=$rc: $out"
[ "$(count 'sudo nvram -p')" -eq 0 ] && [ "$(grep -c -E '^nvram [^-]' "$STUB_LOG")" -eq 0 ] || fail "show apple-accept changed something: $(cat "$STUB_LOG")"
run sh "$OBN" show
echo "$out" | grep -q -x "ob-apple-accept=$ACC" || fail "plain show lost the unknown ob- variable: $out"
printf '%s\t%s\n' "$GUID:ob-autoboot" "1" > "$STUB_NVRAM_P"
run sh "$OBN" show apple-accept
[ $rc -eq 0 ] && [ "$out" = "ob-apple-accept=<absent>" ] || fail "show apple-accept (absent) rc=$rc: $out"
run sh "$OBN" clear apple-accept
[ $rc -eq 0 ] && [ "$(count "sudo nvram -d $GUID:ob-apple-accept")" -eq 1 ] && [ "$(count "nvram -d $GUID:ob-apple-accept")" -eq 1 ] \
  && [ "$(grep -c -E '^nvram -d' "$STUB_LOG")" -eq 1 ] && [ "$(grep -c -E '^nvram [^-]' "$STUB_LOG")" -eq 0 ] || fail "clear apple-accept rc=$rc: $(cat "$STUB_LOG")"
for bad in "show apple" "show apple-accept x" "show all" "clear" "clear apple-accept x" "clear autoboot" "clear all"; do
  # shellcheck disable=SC2086
  run sh "$OBN" $bad
  [ $rc -eq 2 ] && [ ! -s "$STUB_LOG" ] || fail "$bad rc=$rc log=$(cat "$STUB_LOG")"
done
# set cannot write it: the value is the menu's to make (obnvram has no set for it)
run sh "$OBN" set apple-accept "$ACC"
[ $rc -eq 2 ] && [ ! -s "$STUB_LOG" ] || fail "set apple-accept rc=$rc"

# nothing in this whole run named an Apple variable or a name without ob-: every nvram write/delete argument is GUID:ob-*
# (the log of the last run alone is not enough, so replay every kind once more into one log)
: > "$T/all"
for a in "set autoboot on" "set autoboot off" "set timeout 7" "set default macos" "set default $ESP" "clear-fail" "clear apple-accept" "show apple-accept" "reset" "show"; do
  # shellcheck disable=SC2086
  run sh "$OBN" $a; cat "$STUB_LOG" >> "$T/all"
done
if grep -E '^(sudo )?nvram ' "$T/all" | grep -v -E '^(sudo )?nvram -p$' | grep -v -E "^(sudo )?nvram (-d )?$GUID:ob-[a-z0-9-]+(=.*)?\$"; then fail "a call named something but GUID:ob-*"; fi
grep -q -E 'boot-volume|boot-args|alt-boot-volume' "$T/all" && fail "a call named an Apple variable"
grep -q -i -E 'nvram -c|nvram -r|nvram -f' "$T/all" && fail "a bulk nvram option was used"

# the helper's constants are the firmware's: the GUID of ob_settings.h and the window ESP of nvme_window_cfg.h
grep -q "OB_NV_GUID_TEXT \"$GUID\"" "$SRC/ob_settings.h" && grep -q "^OB_NV_GUID=$GUID\$" "$OBN" || fail "OB_NV_GUID differs from ob_settings.h"
cfg=$(grep -B1 'define NVME_WINDOW_ESP_GUID' "$SRC/nvme_window_cfg.h" | head -1 | sed -n 's|^/\* \([0-9a-f-]*\) \*/$|\1|p' | tr a-f A-F)
[ "$cfg" = "$ESP" ] && grep -q "^OB_WIN_ESP_GUID=$ESP\$" "$OBN" || fail "OB_WIN_ESP_GUID differs from nvme_window_cfg.h ($cfg)"

# POSIX sh: no bashisms (checkbashisms when installed) and it parses under dash
[ -x "$OBN" ] || fail "obnvram not executable"
if command -v dash > /dev/null 2>&1; then dash -n "$OBN" || fail "dash -n"; fi
if command -v checkbashisms > /dev/null 2>&1; then checkbashisms "$OBN" || fail "checkbashisms"; fi

[ $fails -eq 0 ] || exit 1
echo "test_obnvram: PASS"
