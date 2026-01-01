#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# tools/mkmedia.sh on a fake ISO (3 MiB sources/install.wim) and a fake driver tree, with 1 MiB chunks: the chunks concatenate to an NTFS volume
# from which ntfscat returns the wim byte for byte, DRIVER.IMG holds OBDRIVER.TAG and the driver tree, SHA256SUMS verifies, and the last
# line carries the CRC32 of the concatenation (the value EL2 prints in "vmsc: lun0 ..."). A missing tool is a SKIP, not a pass.
# Usage: check_mkmedia.sh [mkmedia.sh path]
set -uo pipefail
PATH=$PATH:/usr/sbin:/sbin # mkntfs and mkfs.fat live there and a non-root PATH lacks it
here=$(cd "$(dirname "$0")" && pwd)
script=${1:-$here/../../tools/mkmedia.sh}
for t in xorriso mkntfs ntfscp ntfscat mkfs.fat mcopy mdir mtype python3 split sha256sum cmp; do
    command -v "$t" >/dev/null || { echo "check_mkmedia: SKIP $t"; exit 0; }
done
tmp=$(mktemp -d); trap 'rm -rf "$tmp"' EXIT
fail() { echo "check_mkmedia: FAIL $*"; exit 1; }
crc() { python3 -I -c 'import sys,zlib; print("%x" % zlib.crc32(sys.stdin.buffer.read()))'; }

mkdir -p "$tmp/iso/sources" "$tmp/iso/boot" "$tmp/drv/obans" "$tmp/noinst/sources"
head -c 3145728 /dev/urandom > "$tmp/iso/sources/install.wim"
echo boot > "$tmp/iso/boot/bcd"; echo x > "$tmp/noinst/sources/boot.wim"
echo sys > "$tmp/drv/obans/obans.sys"; echo inf > "$tmp/drv/obans/obans.inf"
echo cmd > "$tmp/drv/install.cmd"; echo exe > "$tmp/drv/rdbench.exe"; echo cer > "$tmp/drv/obans-test.cer"
xorriso -as mkisofs -R -J -o "$tmp/win.iso" "$tmp/iso" >/dev/null 2>&1 || fail "cannot build the fake ISO"
xorriso -as mkisofs -R -J -o "$tmp/noinst.iso" "$tmp/noinst" >/dev/null 2>&1 || fail "cannot build the fake ISO without a wim"

[ -f "$script" ] || fail "$script does not exist"
log=$tmp/run.log
bash "$script" --iso "$tmp/win.iso" --driver "$tmp/drv" --out "$tmp/out" --chunk-mib 1 > "$log" 2>&1 || { cat "$log"; fail "mkmedia exited non-zero"; }
m=$tmp/out/OBMEDIA
last=$(tail -n 1 "$log")
grep -q '^mkmedia: copy .*/OBMEDIA to the root of the PIXEL volume (maintainer procedure, U26)$' "$log" || fail "no owner-procedure line"

n=$(ls "$m"/MEDIA.[0-9][0-9][0-9] | wc -l)
[ "$n" -gt 1 ] || fail "1 MiB chunks gave $n chunk(s)"
[ -f "$m/MEDIA.000" ] && [ -f "$m/MEDIA.$(printf %03d $((n - 1)))" ] || fail "chunk names are not MEDIA.000 .. MEDIA.nnn"
for c in "$m"/MEDIA.[0-9][0-9][0-9]; do [ $(( $(stat -c %s "$c") % 512 )) -eq 0 ] || fail "$c is not whole 512-byte blocks"; done
cat "$m"/MEDIA.[0-9][0-9][0-9] > "$tmp/lun0.img"
[ "$(dd if="$tmp/lun0.img" bs=1 skip=3 count=8 2>/dev/null)" = "NTFS    " ] && [ "$(od -An -tu2 -j11 -N2 "$tmp/lun0.img" | tr -d ' ')" = 512 ] || fail "LUN 0 is not an NTFS volume with 512-byte sectors"
ntfscat -f "$tmp/lun0.img" /sources/install.wim 2>/dev/null | cmp - "$tmp/iso/sources/install.wim" || fail "ntfscat does not return install.wim byte for byte"
[ -n "$(ntfscat -f "$tmp/lun0.img" /OBMEDIA.TAG 2>/dev/null)" ] || fail "no \\OBMEDIA.TAG in LUN 0"

mdir -i "$m/DRIVER.IMG" :: | grep -q OBDRIVER.TAG || fail "no OBDRIVER.TAG in DRIVER.IMG"
for f in install.cmd rdbench.exe obans-test.cer obans/obans.sys obans/obans.inf; do
    mtype -i "$m/DRIVER.IMG" "::/$f" > "$tmp/got" 2>/dev/null && cmp -s "$tmp/got" "$tmp/drv/$f" || fail "DRIVER.IMG lacks \\$f"
done
[ "$(dd if="$m/DRIVER.IMG" bs=1 skip=54 count=8 2>/dev/null)" = "FAT16   " ] || fail "DRIVER.IMG is not a FAT16 volume"
[ "$(stat -c %s "$m/DRIVER.IMG")" -le $((64 << 20)) ] || fail "DRIVER.IMG is over 64 MiB"
(cd "$m" && sha256sum -c --quiet SHA256SUMS) || fail "SHA256SUMS does not verify"

want="mkmedia: lun0 $(( $(stat -c %s "$tmp/lun0.img") >> 20 ))MiB chunks $n crc=0x$(crc < "$tmp/lun0.img") lun1 $(( $(stat -c %s "$m/DRIVER.IMG") >> 10 ))KiB crc=0x$(crc < "$m/DRIVER.IMG")"
[ "$last" = "$want" ] || fail "last line '$last', expected '$want'"

bash "$script" --iso "$tmp/noinst.iso" --driver "$tmp/drv" --out "$tmp/out2" > "$tmp/neg.log" 2>&1 && fail "an ISO without install.wim/esd was accepted"
grep -q 'no sources/install' "$tmp/neg.log" || fail "refusal of an ISO without a wim does not say why"
bash "$script" --iso "$tmp/win.iso" --driver "$tmp/drv" --out "$tmp/out3" --chunk-mib 4096 > "$tmp/neg3.log" 2>&1 && fail "a 4096 MiB chunk was accepted"
grep -q -- '--chunk-mib must be' "$tmp/neg3.log" || fail "refusal of a 4096 MiB chunk does not say why"
# a damaged ISO (cut inside install.wim): the extraction fails, the script must die and leave no OBMEDIA files behind
head -c $(( $(stat -c %s "$tmp/win.iso") / 2 )) "$tmp/win.iso" > "$tmp/cut.iso"
bash "$script" --iso "$tmp/cut.iso" --driver "$tmp/drv" --out "$tmp/out4" > "$tmp/neg4.log" 2>&1 && fail "a truncated ISO was accepted"
grep -q 'damaged ISO' "$tmp/neg4.log" || { cat "$tmp/neg4.log"; fail "refusal of a truncated ISO does not say why"; }
[ -z "$(ls "$tmp/out4/OBMEDIA" 2>/dev/null)" ] || fail "a failed run left files in OBMEDIA"
# a UDF-only ISO: xorriso's ISO 9660/Joliet view has no sources/, so the 7z fallback (named 7z or 7zz) must supply the wim; stub tools first on PATH
wimsize=$(stat -c %s "$tmp/iso/sources/install.wim")
for sz in 7z 7zz; do
    mkdir -p "$tmp/stub-$sz"
    printf '#!/bin/sh\nexit 0\n' > "$tmp/stub-$sz/xorriso"
    printf '#!/bin/sh\ncase "$1" in\nl) echo "Size = %s" ;;\ne) cp "%s" "${3#-o}/" ;;\nesac\n' "$wimsize" "$tmp/iso/sources/install.wim" > "$tmp/stub-$sz/$sz"
    chmod +x "$tmp/stub-$sz/xorriso" "$tmp/stub-$sz/$sz"
    PATH="$tmp/stub-$sz:$PATH" bash "$script" --iso "$tmp/noinst.iso" --driver "$tmp/drv" --out "$tmp/out-$sz" --chunk-mib 1 > "$tmp/udf-$sz.log" 2>&1 || { cat "$tmp/udf-$sz.log"; fail "UDF-only ISO via $sz was refused"; }
    cat "$tmp/out-$sz"/OBMEDIA/MEDIA.[0-9][0-9][0-9] > "$tmp/udf-$sz.img"
    ntfscat -f "$tmp/udf-$sz.img" /sources/install.wim 2>/dev/null | cmp - "$tmp/iso/sources/install.wim" || fail "UDF-only ISO via $sz: wim differs"
done
echo "check_mkmedia: PASS chunks $n"
