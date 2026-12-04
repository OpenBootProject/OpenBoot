#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# tools/obans_package_mode.sh tells a read-only obans package from a write package by what the package holds: a write package names one gate id in
# obans.inf (DeviceName and DiskName end in WRITE <id>), in obans.sys (obans-write-gate=<id>) and in its directory name (-WRITE-<id>), and its vmbuild.log
# shows the driver compiled with that gate and without NVME_NO_WRITE and rdbench with /DNVME_NO_WRITE=1; a read-only package has none of the three
# markers and a log with /DNVME_NO_WRITE=1 on both. Any mixture, a second or different id, a plain directory name for a write package or a WRITE name for a
# read-only one, and a log that shows a writable rdbench or a read-only write driver are refused.
# Usage: check_obans_write_mode.sh
set -u
here=$(cd "$(dirname "$0")" && pwd)
script=$here/../../tools/obans_package_mode.sh
fail=0
bad() { echo "check_obans_write_mode: FAIL: $*" >&2; fail=1; }
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
id=m5pro-install-20261111

# mk <dir name> <ro|write>: a package directory under $tmp
mk() {
    local d=$tmp/$1
    rm -rf "$d"; mkdir -p "$d"
    printf 'DeviceName   = "OpenBoot vANS NVMe disk"\nDiskName     = "obans driver package"\n' > "$d/obans.inf"
    printf 'MZ\0obans-read-only-text\0' > "$d/obans.sys"
    printf 'obans: driver defines /DNVME_NO_WRITE=1\nobans: rdbench defines /DNVME_NO_WRITE=1\n' > "$d/vmbuild.log"
    if [ "$2" = write ]; then
        sed -i "s/\"\$/ WRITE $id\"/" "$d/obans.inf"
        printf 'MZ\0obans-write-gate=%s\0' "$id" > "$d/obans.sys"
        printf 'obans: driver defines /DOBANS_WRITE_GATE_ID=\\"%s\\"\nobans: rdbench defines /DNVME_NO_WRITE=1\n' "$id" > "$d/vmbuild.log"
    fi
    echo "$d"
}
mode() { bash "$script" "$1" 2>/dev/null; }
refused() { # <name> <dir>
    mode "$2" >/dev/null && bad "$1 was accepted"
}

# mkrel <dir name>: a release package: no gate id anywhere, the profile text in the sys, the release define in the log
mkrel() {
    local d=$tmp/$1
    rm -rf "$d"; mkdir -p "$d"
    printf 'DeviceName   = "OpenBoot vANS NVMe disk"\nDiskName     = "obans driver package"\n' > "$d/obans.inf"
    printf 'MZ\0obans-profile=release\0' > "$d/obans.sys"
    printf 'obans: driver defines /DOBANS_RELEASE=1\nobans: rdbench defines /DNVME_NO_WRITE=1\n' > "$d/vmbuild.log"
    echo "$d"
}
d=$(mkrel build-abc-RELEASE); [ "$(mode "$d")" = release ] || bad "the good release package was not accepted as 'release'"
rm "$d/vmbuild.log"; [ "$(mode "$d")" = release ] || bad "a release package without a vmbuild.log (a staged one) was not accepted"
d=$(mkrel build-abc-RELEASE); sed -i 's|/DOBANS_RELEASE=1|/DNVME_NO_WRITE=1|' "$d/vmbuild.log"; refused "a release package whose log shows a read-only driver" "$d"
d=$(mkrel build-abc-RELEASE); sed -i 's|/DOBANS_RELEASE=1|/DOBANS_RELEASE=1 /DNVME_NO_WRITE=1|' "$d/vmbuild.log"; refused "a release package whose log shows NVME_NO_WRITE as well" "$d"
d=$(mkrel build-abc-RELEASE); sed -i 's|/DOBANS_RELEASE=1|/DOBANS_RELEASE=1 /DOBANS_WRITE_GATE_ID=\\"x\\"|' "$d/vmbuild.log"; refused "a release package whose log shows a gate id as well" "$d"
d=$(mkrel build-abc-RELEASE); sed -i 's|rdbench defines /DNVME_NO_WRITE=1|rdbench defines |' "$d/vmbuild.log"; refused "a release package with a writable rdbench" "$d"
d=$(mkrel build-abc-WRITE-release); refused "a release package in a WRITE-named directory" "$d"
d=$(mkrel build-abc-RELEASE); sed -i 's|"$| WRITE x"|' "$d/obans.inf"; refused "a release package whose INF carries WRITE" "$d"
d=$(mkrel build-abc-RELEASE); printf 'MZ\0obans-profile=release\0obans-write-gate=%s\0' "$id" > "$d/obans.sys"; refused "a sys with the release profile and a gate id" "$d"
d=$(mkrel build-abc-RELEASE); printf 'MZ\0obans-profile=beta\0' > "$d/obans.sys"; refused "a sys with another profile" "$d"
d=$(mkrel build-abc-RELEASE); printf 'MZ\0obans-profile=release\0obans-profile=beta\0' > "$d/obans.sys"; refused "a sys with two profiles" "$d"
d=$(mk build-abc-RELEASE ro); [ "$(mode "$d")" = ro ] || bad "a read-only package in a RELEASE-named directory was not 'ro'"

d=$(mk build-abc-WRITE-$id write); [ "$(mode "$d")" = "write $id" ] || bad "the good write package was not accepted as 'write $id'"
d=$(mk build-abc ro); [ "$(mode "$d")" = ro ] || bad "the good read-only package was not accepted as 'ro'"
rm "$d/vmbuild.log"; [ "$(mode "$d")" = ro ] || bad "a package without a vmbuild.log (a staged one) was not accepted"

d=$(mk build-abc write); refused "a write package in a plain directory" "$d"
d=$(mk build-abc-WRITE-$id ro); refused "a read-only package in a WRITE directory" "$d"
d=$(mk build-abc-WRITE-$id write); printf 'MZ\0' > "$d/obans.sys"; refused "a write INF and directory with a sys that has no gate" "$d"
d=$(mk build-abc-WRITE-$id write); sed -i 's/ WRITE [^"]*"/"/' "$d/obans.inf"; refused "a write package whose INF has no WRITE" "$d"
d=$(mk build-abc-WRITE-$id write); sed -i '/^DiskName/s/ WRITE [^"]*"/"/' "$d/obans.inf"; refused "a write package whose DiskName lacks WRITE" "$d"
d=$(mk build-abc-WRITE-$id write); sed -i '/^DeviceName/s/'$id'/other-id/' "$d/obans.inf"; refused "a different gate id in the INF" "$d"
d=$(mk build-abc-WRITE-$id write); printf 'MZ\0obans-write-gate=other-id\0' > "$d/obans.sys"; refused "a different gate id in the sys" "$d"
d=$(mk build-abc-WRITE-other-id write); refused "a different gate id in the directory name" "$d"
d=$(mk build-abc-WRITE-$id write); printf 'obans-write-gate=%s\0obans-write-gate=%s-2\0' "$id" "$id" > "$d/obans.sys"; refused "two gate ids in the sys" "$d"
d=$(mk build-abc-WRITE-$id write); sed -i 's|/DOBANS_WRITE_GATE_ID=\\"[^"]*\\"|/DNVME_NO_WRITE=1|' "$d/vmbuild.log"; refused "a write package whose log shows a read-only driver" "$d"
d=$(mk build-abc-WRITE-$id write); sed -i 's|WRITE_GATE_ID=|NVME_NO_WRITE=1 /DOBANS_WRITE_GATE_ID=|' "$d/vmbuild.log"; refused "a write package whose log shows both defines" "$d"
d=$(mk build-abc-WRITE-$id write); sed -i 's|rdbench defines /DNVME_NO_WRITE=1|rdbench defines |' "$d/vmbuild.log"; refused "a writable rdbench" "$d"
d=$(mk build-abc ro); sed -i 's|driver defines /DNVME_NO_WRITE=1|driver defines |' "$d/vmbuild.log"; refused "a read-only package whose log shows a driver without the define" "$d"
d=$(mk build-abc ro); sed -i '/rdbench defines/d' "$d/vmbuild.log"; refused "a log without the rdbench line" "$d"
d=$(mk build-abc ro); rm "$d/obans.sys"; refused "a package without obans.sys" "$d"

[ "$fail" -eq 0 ] && echo "check_obans_write_mode: ok"
exit $fail
