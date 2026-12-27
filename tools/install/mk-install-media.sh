#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# sh mk-install-media.sh <openboot-full.bin> <proxy-e9e9637.bin> <dir>: <dir>/obinstall/ with the two objects, the two scripts and
# SHA256SUMS, ready to be copied to the carrier's FAT profile. `obpack.py verify --bin <bin> [--fd <fd>] <full object>` runs on the full
# object (OBPACK replaces the tool path). OB_BIN names the openboot.bin the object was packed from and OB_FD its FD: with them verify
# also proves the object holds exactly those files. Without OB_BIN the bin is cut from the object's first OB_IMAGE_SPAN (0x2000000, layouts 2 and 3) bytes, so only
# the structure is proved (size, header crc, FD base, FD crc, zero padding; layout 3: the object is 0x2844000 bytes with the install slot, a filled slot must be well formed).
set -eu
here=$(cd "$(dirname "$0")" && pwd)
[ $# -eq 3 ] || { echo "usage: sh mk-install-media.sh <openboot-full.bin> <proxy-e9e9637.bin> <dir>" >&2; exit 64; }
full=$1; proxy=$2; out=$3/obinstall
OBPACK=${OBPACK:-$here/../obpack.py}

# BSD wc -c pads its number: $((..)) takes it, a string compare would not
psize=$(wc -c < "$proxy") || { echo "mk-install-media: cannot read $proxy" >&2; exit 1; }
[ "$((psize + 0))" -eq 5046272 ] || { echo "mk-install-media: $proxy is not 5046272 bytes" >&2; exit 1; }
# never a lab image (ob-lab-image: 1, for one boot over the cable), nor an object without the banner of every OpenBoot image: that one cannot be checked (as install-object.sh)
cnt() { LC_ALL=C grep -acF "$1" "$full" 2>/dev/null; }
case $(cnt 'nvme: build ') in '' | 0 | *[!0-9]*) echo "mk-install-media: $full cannot be checked for the lab marker (the text of an OpenBoot image is not found in it)" >&2; exit 1 ;; esac
[ "$(cnt 'ob-lab-image: 1')" = 0 ] || { echo "mk-install-media: $full is a lab image (ob-lab-image: 1): never to be installed" >&2; exit 1; }
# a target that already holds files could keep a stale object on the stick
[ ! -e "$out" ] || [ -z "$(ls -A "$out" 2>/dev/null)" ] || { echo "mk-install-media: $out exists and is not empty, remove it first" >&2; exit 1; }
bin=${OB_BIN:-}
if [ -z "$bin" ]; then
    # a template: an old BSD mktemp refuses a call without one
    vtmp=$(mktemp -d "${TMPDIR:-/tmp}/obinstall.XXXXXX") && [ -d "$vtmp" ] || { echo "mk-install-media: mktemp failed" >&2; exit 1; }
    trap 'rm -rf "$vtmp"' EXIT
    head -c 33554432 "$full" > "$vtmp/openboot.bin"
    bin=$vtmp/openboot.bin
    echo "mk-install-media: OB_BIN not set, verifying the object's structure only" >&2
fi
python3 -I "$OBPACK" verify --bin "$bin" ${OB_FD:+--fd "$OB_FD"} "$full"
mkdir -p "$out"
cp "$full" "$out/openboot-full.bin"
cp "$proxy" "$out/proxy-e9e9637.bin"
cp "$here/install-object.sh" "$here/rollback-proxy.sh" "$out/"
# sha256sum is GNU; macOS has shasum -a 256 (same "hash  name" lines)
if command -v sha256sum > /dev/null 2>&1; then
    sumcmd="sha256sum"
elif command -v shasum > /dev/null 2>&1; then
    sumcmd="shasum -a 256"
else
    echo "mk-install-media: neither sha256sum nor shasum found" >&2; exit 1
fi
(cd "$out" && $sumcmd openboot-full.bin proxy-e9e9637.bin install-object.sh rollback-proxy.sh > SHA256SUMS) || { echo "mk-install-media: $sumcmd failed" >&2; exit 1; }
# recoveryOS has no shasum (perl); the one-word wrappers check md5 (/sbin/md5)
if command -v md5sum > /dev/null 2>&1; then (cd "$out" && md5sum openboot-full.bin proxy-e9e9637.bin > MD5SUMS); else (cd "$out" && for f in openboot-full.bin proxy-e9e9637.bin; do echo "$(md5 -q $f)  $f"; done > MD5SUMS); fi
cp "$here/media-root/install" "$here/media-root/rollback" "$3/"
[ "$(wc -l < "$out/SHA256SUMS" | tr -d ' ')" = 4 ] || { echo "mk-install-media: SHA256SUMS is incomplete" >&2; exit 1; }
echo "mk-install-media: $out"
