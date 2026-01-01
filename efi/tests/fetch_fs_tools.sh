#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# Fetch the *external* tools the exFAT/NTFS tests use to create and cross-check images.
# They are test dependencies only (never linked into or shipped with the product):
#   exfatprogs  mkfs.exfat (format) / fsck.exfat (independent validation of exfat_writer.py output)
#   ntfs-3g     mkntfs / ntfsls / ntfscat        (image creation + independent reader)
#   libntfs-3g  used by efi/tests/tools/ntfs_populate.c to copy trees into NTFS images
# Works without root: `apt-get download` + `dpkg -x` into DEST.
# usage: efi/tests/fetch_fs_tools.sh [DEST]     (default /tmp/openboot/fstools)
set -euo pipefail
DEST=${1:-${OPENBOOT_FSTOOLS:-/tmp/openboot/fstools}}
HERE=$(cd "$(dirname "$0")" && pwd)
mkdir -p "$DEST/debs"
cd "$DEST/debs"
apt-get download exfatprogs ntfs-3g libntfs-3g89t64 ntfs-3g-dev >/dev/null
for pkg in exfatprogs ntfs-3g libntfs-3g89t64 ntfs-3g-dev; do
    rm -rf "$DEST/$pkg"
    dpkg -x "$pkg"_*.deb "$DEST/$pkg"
done
LIB="$DEST/libntfs-3g89t64/usr/lib/x86_64-linux-gnu"
gcc -O2 -Wall -I"$DEST/ntfs-3g-dev/usr/include/ntfs-3g" \
    "$HERE/tools/ntfs_populate.c" "$LIB/libntfs-3g.so.89" -Wl,-rpath,"$LIB" \
    -o "$DEST/ntfs_populate"
echo "fs test tools ready in $DEST"
