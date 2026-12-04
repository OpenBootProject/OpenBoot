#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# Says whether an obans package is read-only or a release package, from what it contains, and refuses a package whose parts disagree. Prints "ro" or "release".
# The gated write package (WRITE <id> in obans.inf, obans-write-gate=<id> in obans.sys, a -WRITE-<id> directory) is retired (M2): it is refused with a pointer to
# docs-src/developers/nvme-write-gate-migration.md. A read-only package has none of those markers. A vmbuild.log in the directory must show the driver compiled with the matching
# define and rdbench compiled with /DNVME_NO_WRITE=1.
# A release package is the one published build: obans.sys holds the text obans-profile=release and no gate id, obans.inf and the directory name carry no WRITE marker
# (the same bytes for every machine), and a vmbuild.log shows the driver compiled with /DOBANS_RELEASE=1 alone. Whether it ever writes is decided by the EL2 info page at run time.
# Usage: obans_package_mode.sh <package dir>
set -u
[ $# -eq 1 ] || { echo "usage: $0 <package dir>" >&2; exit 2; }
pkg=${1%/}
die() { echo "obans_package_mode: $*" >&2; exit 1; }
[ -f "$pkg/obans.inf" ] && [ -f "$pkg/obans.sys" ] || die "$pkg lacks obans.inf or obans.sys"

# the id after the marker in each of the three places, "" when the place has no marker
dir_id=$(basename "$(cd "$pkg" && pwd)" | sed -n 's/.*-WRITE-\([A-Za-z0-9-]*\)$/\1/p')
dir_has=$(basename "$(cd "$pkg" && pwd)" | grep -c WRITE)
sys_ids=$(grep -a -o 'obans-write-gate=[A-Za-z0-9-]*' "$pkg/obans.sys" | sort -u)
sys_n=$(printf '%s\n' "$sys_ids" | grep -c .)
sys_id=${sys_ids#obans-write-gate=}
inf_has=$(grep -a -c WRITE "$pkg/obans.inf")
inf_names=$(grep -a -E '^(DeviceName|DiskName)[[:space:]]*=' "$pkg/obans.inf" | sed -n 's/.* WRITE \([A-Za-z0-9-]*\)"[[:space:]]*\r*$/\1/p' | sort -u)
inf_id=$inf_names

rel_n=$(grep -a -o 'obans-profile=[A-Za-z0-9-]*' "$pkg/obans.sys" | sort -u | grep -c .)
rel_ok=$(grep -a -o 'obans-profile=release' "$pkg/obans.sys" | sort -u | grep -c .)
if [ "$rel_n" != 0 ]; then
    [ "$rel_n" = 1 ] && [ "$rel_ok" = 1 ] || die "obans.sys names a profile other than, or besides, obans-profile=release"
    [ "$sys_n" = 0 ] || die "obans.sys names both the release profile and a write gate"
    [ "$dir_has" = 0 ] && [ "$inf_has" = 0 ] || die "a release package carries no WRITE marker in its directory name or obans.inf (it is the same package for every machine)"
    mode=release
elif [ "$dir_has" = 0 ] && [ "$sys_n" = 0 ] && [ "$inf_has" = 0 ]; then
    mode=ro
else
    die "a gated write package (WRITE <id>) is retired (M2): the write-capable package is the release one (build.cmd release); see docs-src/developers/nvme-write-gate-migration.md"
fi

if [ -f "$pkg/vmbuild.log" ]; then
    drv=$(grep -a '^obans: driver defines ' "$pkg/vmbuild.log" | tr -d '\r')
    bench=$(grep -a '^obans: rdbench defines ' "$pkg/vmbuild.log" | tr -d '\r')
    [ "$bench" = "obans: rdbench defines /DNVME_NO_WRITE=1" ] || die "vmbuild.log: rdbench was not compiled with /DNVME_NO_WRITE=1 alone ($bench)"
    if [ "$mode" = ro ]; then
        [ "$drv" = "obans: driver defines /DNVME_NO_WRITE=1" ] || die "vmbuild.log: the driver line is not /DNVME_NO_WRITE=1 ($drv)"
    elif [ "$mode" = release ]; then
        [ "$drv" = "obans: driver defines /DOBANS_RELEASE=1" ] || die "vmbuild.log: the driver line is not /DOBANS_RELEASE=1 alone ($drv)"
    fi
fi
echo "$mode"
