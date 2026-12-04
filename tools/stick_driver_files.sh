#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# Stages the obans driver package for the install stick: copies exactly obans.inf, obans.sys, obans.cat, obans-test.cer and rdbench.exe from
# <package dir> into <out dir>/obans/ (a read-only package) or <out dir>/obans-write/ (a write package, see obans_package_mode.sh). A write package goes only
# into an out dir named ...-WRITE-<its gate id>, a release package only into one named ...-WRITE-release, a read-only one only into an out dir without WRITE
# in its name, and the other folder must not exist there.
# Refuses any other file, a missing one, and an obans.inf that mentions diskpart, format, clean or bcdedit: the stick
# carries no partitioning or BCD script. Nothing is copied unless every check passes.
# Usage: stick_driver_files.sh <package dir> <out dir>
set -euo pipefail
[ $# -eq 2 ] || { echo "usage: $0 <package dir> <out dir>" >&2; exit 2; }
pkg=$1 out=$2
want="obans-test.cer obans.cat obans.inf obans.sys rdbench.exe"
die() { echo "stick_driver_files: $*" >&2; exit 1; }

[ -d "$pkg" ] || die "$pkg is not a directory"
have=$(cd "$pkg" && find . -mindepth 1 | sed 's|^\./||' | LC_ALL=C sort | tr '\n' ' ')
[ "$have" = "$(echo "$want" | tr ' ' '\n' | LC_ALL=C sort | tr '\n' ' ')" ] || die "package must hold exactly: $want (found: $have)"
for f in $want; do [ -f "$pkg/$f" ] || die "$f is not a regular file"; done
# only the INF is text; the signed binaries and the catalog are not searched
rc=0; grep -aiqE 'diskpart|bcdedit|clean|format ' "$pkg/obans.inf" || rc=$?
[ "$rc" -eq 1 ] || die "script command in a text file (or a text file is unreadable)"

mode=$(bash "$(dirname "$0")/obans_package_mode.sh" "$pkg") || die "obans_package_mode.sh refused the package"
outname=$(basename "${out%/}")
case "$mode" in
ro)
    case "$outname" in *WRITE*) die "a read-only package does not go into the WRITE-named $out" ;; esac
    sub=obans; other=obans-write ;;
release)
    case "$outname" in *-WRITE-release) ;; *) die "a release package goes only into a directory named ...-WRITE-release, not $out" ;; esac
    sub=obans-write; other=obans ;;
write*)
    case "$outname" in *"-WRITE-${mode#write }") ;; *) die "a write package (${mode#write }) goes only into a directory named ...-WRITE-${mode#write }, not $out" ;; esac
    sub=obans-write; other=obans ;;
esac
[ ! -e "$out/$other" ] || die "$out already holds $other"

mkdir -p "$out/$sub"
for f in $want; do cp "$pkg/$f" "$out/$sub/$f"; done
echo "stick_driver_files: staged 5 files ($mode) in $out/$sub"
