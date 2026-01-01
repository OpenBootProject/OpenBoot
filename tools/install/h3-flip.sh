#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# H3 probe: flip one zero padding byte of the installed object, or restore.
#   h3-flip.sh flip|restore <preboot-object> <backup>
set -u
PKG2=41910272  # 0x27f8000 = package header inside the 48 MiB payload, layout 2
PKG3=41222144  # 0x27b8000 = the same, layout 3 (256 KiB install slot behind the header)
PAD=8192       # 0x2000: unused zero tail of the package header
SIZE=50331648  # raw payload size; the installed Image4 wrapper is larger
die() { echo "h3-flip: $*" >&2; exit 1; }
[ $# -eq 3 ] || die "usage: h3-flip.sh flip|restore <preboot-object> <backup>"
mode=$1; obj=$2; bak=$3
[ -f "$obj" ] || die "no such object: $obj"
sz=$(wc -c < "$obj" | tr -d ' ')
[ "$sz" -ge "$SIZE" ] || die "object size is $sz, expected at least $SIZE; refusing"
sum() { md5 -q "$1" 2>/dev/null || md5sum "$1" | cut -d' ' -f1; }
# Offset of the Mach-O payload inside the file: 0 for a raw object, else the position of the
# Mach-O magic (cf fa ed fe) inside the first 256 bytes of the Image4 wrapper.
base=$(od -An -v -tx1 -N256 "$obj" | tr -d ' \n' | awk '{ i = index($0, "cffaedfe"); if (i) print (i - 1) / 2 }')
[ -n "$base" ] || die "no Mach-O magic in the first 256 bytes; refusing"
[ $((base + SIZE)) -le "$sz" ] || die "payload at $base does not fit in $sz bytes; refusing"
PKG=
for cand in $PKG3 $PKG2; do
    magic=$(dd if="$obj" bs=1 skip=$((base + cand)) count=8 2>/dev/null)
    if [ "$magic" = "OBFDPKG1" ]; then PKG=$cand; break; fi
done
[ -n "$PKG" ] || die "no OBFDPKG1 package header at payload+0x27b8000 (layout 3) or +0x27f8000 (layout 2); refusing"
OFF=${OB_H3_OFF:-$((base + PKG + PAD))}
byte() { dd if="$1" bs=1 skip="$OFF" count=1 2>/dev/null | od -An -tx1 | tr -d ' \n'; }
case $mode in
flip)
    [ ! -e "$bak" ] || die "backup exists: $bak; refusing"
    old=$(byte "$obj")
    [ "$old" = "00" ] || die "byte at offset $OFF is 0x$old, not 0x00; refusing"
    cp "$obj" "$bak" || die "backup copy failed"
    m0=$(sum "$obj"); mb=$(sum "$bak")
    [ "$m0" = "$mb" ] || { rm -f "$bak"; die "backup md5 mismatch"; }
    new=ff
    printf '\377' | dd of="$obj" bs=1 seek="$OFF" count=1 conv=notrunc 2>/dev/null || die "write failed"
    [ "$(byte "$obj")" = "$new" ] || die "verify after flip failed"
    echo "offset: $OFF (0x$(printf '%x' "$OFF"))"
    echo "old byte: 0x$old  new byte: 0x$new"
    echo "md5 original: $m0"
    echo "md5 flipped:  $(sum "$obj")"
    ;;
restore)
    [ -f "$bak" ] || die "no backup: $bak"
    bs=$(wc -c < "$bak" | tr -d ' ')
    [ "$bs" = "$sz" ] || die "backup size is $bs, object is $sz"
    cp "$bak" "$obj" || die "restore copy failed"
    [ "$(sum "$obj")" = "$(sum "$bak")" ] || die "restore md5 mismatch"
    echo "restored; md5 $(sum "$obj")"
    ;;
*) die "mode must be flip or restore" ;;
esac
