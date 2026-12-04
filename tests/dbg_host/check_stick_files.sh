#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# tools/stick_driver_files.sh stages exactly obans.inf, obans.sys, obans.cat, obans-test.cer and rdbench.exe into <out>/obans/ and nothing
# else: an extra file (an install.cmd) refuses, so does a missing one, and so does an obans.inf that mentions diskpart, format, clean or bcdedit
# (the stick carries no partitioning or BCD script). rdbench.c opens the disk for reading only.
# A write package (see obans_package_mode.sh) is staged into <out>/obans-write/ and only when <out> is named ...-WRITE-<its gate id>; a read-only package
# goes into <out>/obans/ and never into a WRITE-named out dir; the other folder must not exist there.
# Usage: check_stick_files.sh
set -u
here=$(cd "$(dirname "$0")" && pwd)
root=$here/../..
script=$root/tools/stick_driver_files.sh
fail=0
bad() { echo "check_stick_files: FAIL: $*" >&2; fail=1; }
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

files="obans.inf obans.sys obans.cat obans-test.cer rdbench.exe"
fresh() { rm -rf "$tmp/pkg" "$tmp/out"; mkdir "$tmp/pkg"; for f in $files; do echo "$f" > "$tmp/pkg/$f"; done; }
refused() { # <name>: the staging run fails and leaves nothing behind
    bash "$script" "$tmp/pkg" "$tmp/out" >/dev/null 2>&1 && bad "$1 was accepted"
    [ -e "$tmp/out/obans" ] && bad "$1 left files in the output"
}

[ -f "$script" ] || { echo "check_stick_files: FAIL: $script missing" >&2; exit 1; }

fresh
bash "$script" "$tmp/pkg" "$tmp/out" >/dev/null 2>&1 || bad "the good package was refused"
[ "$(ls "$tmp/out/obans" | sort | tr '\n' ' ')" = "obans-test.cer obans.cat obans.inf obans.sys rdbench.exe " ] || bad "the good package did not give exactly the 5 files"
[ "$(find "$tmp/out" -type f | wc -l)" -eq 5 ] || bad "the output holds more than the 5 files"

fresh; echo 'echo off' > "$tmp/pkg/install.cmd"; refused "an extra install.cmd"
fresh; rm "$tmp/pkg/obans.cat"; refused "a package without obans.cat"
for w in diskpart xdiskpart "format c:" clean cleanup bcdedit; do
    fresh; echo "run $w now" > "$tmp/pkg/obans.inf"; refused "obans.inf mentioning '$w'"
done

# write packages: wpkg <package dir name> <gate id in the sys>; the INF and the directory name carry the gate id g
g=m5pro-install-20261111
wpkg() { rm -rf "$tmp/$1" "$tmp/wout"; mkdir "$tmp/$1"; for f in $files; do echo "$f" > "$tmp/$1/$f"; done
    printf 'DeviceName = "OpenBoot vANS NVMe disk WRITE %s"\nDiskName = "obans driver package WRITE %s"\n' "$g" "$g" > "$tmp/$1/obans.inf"
    printf 'MZ\0obans-write-gate=%s\0' "$2" > "$tmp/$1/obans.sys"; }
stage() { bash "$script" "$tmp/$1" "$tmp/$2" >/dev/null 2>&1; }
wpkg pkg-WRITE-$g $g; stage pkg-WRITE-$g stick-abc-WRITE-$g || bad "the good write package was refused"
[ "$(ls "$tmp/stick-abc-WRITE-$g/obans-write" | sort | tr '\n' ' ')" = "obans-test.cer obans.cat obans.inf obans.sys rdbench.exe " ] || bad "the write package did not give exactly the 5 files in obans-write"
[ ! -e "$tmp/stick-abc-WRITE-$g/obans" ] || bad "a write package left an obans folder"
rm -rf "$tmp/stick-abc-WRITE-$g"
wpkg pkg-WRITE-$g $g; stage pkg-WRITE-$g stick-abc && bad "a write package into a read-only-named out dir was accepted"
[ ! -e "$tmp/stick-abc" ] || bad "the refused write package left an out dir"
wpkg pkg-WRITE-$g $g; stage pkg-WRITE-$g stick-abc-WRITE-other-id && bad "a write package into an out dir with another gate id was accepted"
wpkg pkg-WRITE-$g $g; mkdir -p "$tmp/stick-abc-WRITE-$g/obans"; stage pkg-WRITE-$g stick-abc-WRITE-$g && bad "a write package into an out dir that already holds obans was accepted"
rm -rf "$tmp/stick-abc-WRITE-$g"
wpkg pkg-plain $g; stage pkg-plain stick-abc-WRITE-$g && bad "a write package in a plain-named package dir was accepted"
wpkg pkg-WRITE-$g other-id; stage pkg-WRITE-$g stick-abc-WRITE-$g && bad "a write package whose sys names another gate was accepted"
fresh; mkdir "$tmp/out-WRITE-$g"; bash "$script" "$tmp/pkg" "$tmp/out-WRITE-$g" >/dev/null 2>&1 && bad "a read-only package into a WRITE-named out dir was accepted"
[ ! -e "$tmp/out-WRITE-$g/obans" ] || bad "the refused read-only package left files in the WRITE-named out dir"
fresh; mkdir -p "$tmp/out/obans-write"; bash "$script" "$tmp/pkg" "$tmp/out" >/dev/null 2>&1 && bad "a read-only package into an out dir that holds obans-write was accepted"

# release packages: no gate id, no WRITE in the INF or the package directory; staged into <out>/obans-write/ and only into an out dir named ...-WRITE-release
rpkg() { rm -rf "$tmp/$1" "$tmp/rout"; mkdir "$tmp/$1"; for f in $files; do echo "$f" > "$tmp/$1/$f"; done
    printf 'DeviceName = "OpenBoot vANS NVMe disk"\nDiskName = "obans driver package"\n' > "$tmp/$1/obans.inf"
    printf 'MZ\0obans-profile=release\0' > "$tmp/$1/obans.sys"; }
rpkg pkg-rel; stage pkg-rel stick-abc-WRITE-release || bad "the good release package was refused"
[ "$(ls "$tmp/stick-abc-WRITE-release/obans-write" | sort | tr '\n' ' ')" = "obans-test.cer obans.cat obans.inf obans.sys rdbench.exe " ] || bad "the release package did not give exactly the 5 files in obans-write"
[ ! -e "$tmp/stick-abc-WRITE-release/obans" ] || bad "a release package left an obans folder"
rm -rf "$tmp/stick-abc-WRITE-release"
rpkg pkg-rel; stage pkg-rel stick-abc && bad "a release package into a read-only-named out dir was accepted"
[ ! -e "$tmp/stick-abc" ] || bad "the refused release package left an out dir"
rpkg pkg-rel; stage pkg-rel stick-abc-WRITE-$g && bad "a release package into a gate-named out dir was accepted"
rpkg pkg-rel; mkdir -p "$tmp/stick-abc-WRITE-release/obans"; stage pkg-rel stick-abc-WRITE-release && bad "a release package into an out dir that already holds obans was accepted"
rm -rf "$tmp/stick-abc-WRITE-release"
wpkg pkg-WRITE-$g $g; stage pkg-WRITE-$g stick-abc-WRITE-release && bad "a gated write package into the release out dir was accepted"
rpkg pkg-WRITE-release; stage pkg-WRITE-release stick-abc-WRITE-release && bad "a release package in a WRITE-named package dir was accepted"

[ "$(grep -c GENERIC_WRITE "$root/win/obans/tools/rdbench.c")" = 0 ] || bad "rdbench.c mentions GENERIC_WRITE"

[ "$fail" -eq 0 ] && echo "check_stick_files: ok"
exit $fail
