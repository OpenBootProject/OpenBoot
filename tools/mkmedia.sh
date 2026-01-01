#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# Builds the OBMEDIA payload for the RAM media loader (openboot/src/obmedia.c) without mounting anything and without root:
#   <out>/OBMEDIA/MEDIA.000.. LUN 0, a superfloppy NTFS volume (512-byte sectors) holding \sources\install.wim (or install.esd) and \OBMEDIA.TAG,
#                             split into chunks (each < 4 GiB: the stick is FAT32)
#   <out>/OBMEDIA/DRIVER.IMG  LUN 1, a FAT16 superfloppy (16..64 MiB) holding the --driver tree and \OBDRIVER.TAG (at most 64 MiB)
#   <out>/OBMEDIA/SHA256SUMS
# Last line: "mkmedia: lun0 <MiB>MiB chunks <n> crc=0x<x> lun1 <KiB>KiB crc=0x<x>", the CRC32 (zlib) EL2 prints in its vmsc: lines.
# Peak disk use under --out is about 3x the wim (extracted wim, lun0.img, chunks). A failed run removes its partial OBMEDIA files.
# Copying OBMEDIA\ onto the stick is the maintainer's procedure (U26); this script never touches a device.
# Tools: xorriso or 7z (ISO extraction), mkntfs + ntfscp + libntfs-3g (ntfs-3g, for \sources), mkfs.fat, mcopy (mtools), python3 (CRC32), split, sha256sum.
set -euo pipefail
PATH=$PATH:/usr/sbin:/sbin # mkntfs and mkfs.fat live there and a non-root PATH lacks it

usage() { echo "usage: $0 --iso <Win11 ARM64 ISO> --driver <dir> --out <dir> [--chunk-mib 2048]" >&2; exit 2; }
die() { echo "mkmedia: $*" >&2; exit 1; }

iso= driver= out= chunk_mib=2048
while [ $# -gt 0 ]; do
    [ $# -ge 2 ] || usage
    case $1 in
        --iso) iso=$2 ;;
        --driver) driver=$2 ;;
        --out) out=$2 ;;
        --chunk-mib) chunk_mib=$2 ;;
        *) usage ;;
    esac
    shift 2
done
[ -n "$iso" ] && [ -n "$driver" ] && [ -n "$out" ] || usage
[[ $chunk_mib =~ ^[1-9][0-9]*$ ]] && [ "$chunk_mib" -lt 4096 ] || die "--chunk-mib must be 1..4095 (a chunk is one FAT32 file)"
[ -f "$iso" ] || die "no such ISO: $iso"
[ -d "$driver" ] || die "no such driver directory: $driver"
for t in mkntfs ntfscp mkfs.fat mcopy python3 split sha256sum; do command -v "$t" >/dev/null || die "missing tool $t"; done
sevenz=; for t in 7z 7zz; do if command -v "$t" >/dev/null; then sevenz=$t; break; fi; done
command -v xorriso >/dev/null || [ -n "$sevenz" ] || die "missing tool xorriso or 7z (7zz)"

MIB=1048576
dest=$out/OBMEDIA
mkdir -p "$dest"
rm -f "$dest"/MEDIA.[0-9][0-9][0-9] "$dest/DRIVER.IMG" "$dest/SHA256SUMS"
work=$(mktemp -d "$out/.mkmedia.XXXXXX"); trap 'rc=$?; rm -rf "$work"; [ "$rc" -eq 0 ] || rm -f "$dest"/MEDIA.[0-9][0-9][0-9] "$dest/DRIVER.IMG" "$dest/SHA256SUMS"' EXIT

# --- LUN 0 ---
wim=
# iso_size EXTRACTOR NAME prints the size the ISO records for sources/NAME, or nothing when that view of the ISO has no such file
iso_size() {
    if [ "$1" = xorriso ]; then
        xorriso -osirrox on -joliet on -indev "$iso" -find "/sources/$2" -type f -exec lsdl 2>/dev/null | awk '/^-/ { print $5; exit }'
    else
        "$sevenz" l -slt "$iso" "sources/$2" 2>/dev/null | awk '/^Size = / { print $3; exit }'
    fi
}
# xorriso reads only the ISO 9660/Joliet view; a Microsoft ISO is UDF-only there (just README.TXT), so 7z (reads UDF) is the fallback
extractors=; command -v xorriso >/dev/null && extractors=xorriso; [ -z "$sevenz" ] || extractors="$extractors 7z"
for name in install.wim install.esd; do
    for extractor in $extractors; do
        want=$(iso_size "$extractor" "$name" || true)
        [ -n "$want" ] && break
    done
    [ -n "$want" ] || continue
    if [ "$extractor" = xorriso ]; then
        xorriso -osirrox on -joliet on -indev "$iso" -extract "/sources/$name" "$work/$name" >/dev/null 2>&1 || die "cannot extract sources/$name from $iso (damaged ISO?)"
    else
        "$sevenz" e -y -o"$work" "$iso" "sources/$name" >/dev/null 2>&1 || die "cannot extract sources/$name from $iso (damaged ISO?)"
    fi
    [ "$(stat -c %s "$work/$name")" = "$want" ] || die "extracted sources/$name is $(stat -c %s "$work/$name") bytes, the ISO records $want (damaged ISO?)"
    wim=$name; break
done
[ -n "$wim" ] || die "no sources/install.wim or sources/install.esd in $iso"
printf 'OBMEDIA\n' > "$work/OBMEDIA.TAG"

files=$(( $(stat -c %s "$work/$wim") + $(stat -c %s "$work/OBMEDIA.TAG") ))
slack=$(( files / 20 )); [ "$slack" -ge $((8 * MIB)) ] || slack=$((8 * MIB)) # files + 5 %, never less than the NTFS metadata of a small volume needs
lun0_mib=$(( (files + slack + MIB - 1) / MIB ))
lun0_bytes=$(( lun0_mib * MIB ))
[ "$lun0_bytes" -le $((8 * 1024 * MIB)) ] || die "media is $lun0_mib MiB, the loader takes at most 8192 MiB"
n=$(( (lun0_bytes + chunk_mib * MIB - 1) / (chunk_mib * MIB) ))
[ "$n" -le 64 ] || die "$n chunks, the loader takes at most 64 (use a larger --chunk-mib)"

img=$work/lun0.img
truncate -s "$lun0_bytes" "$img"
mkntfs -F -Q -q -s 512 -L OBMEDIA "$img" >/dev/null 2>&1 || die "mkntfs failed"
# ntfscp does not create directories and there is no mkdir tool in ntfs-3g: \sources is made through libntfs-3g (ntfs_create), no mount, no root
python3 -I - "$img" sources > "$work/mkdir.log" 2>&1 <<'PY' || { cat "$work/mkdir.log" >&2; die "cannot create \\sources in the NTFS volume"; }
import ctypes, ctypes.util, stat, sys
img, name = sys.argv[1], sys.argv[2]
lib = None
for n in (ctypes.util.find_library("ntfs-3g"), "libntfs-3g.so", "libntfs-3g.so.89", "libntfs-3g.so.88"):
    try:
        lib = ctypes.CDLL(n) if n else None
    except OSError:
        lib = None
    if lib:
        break
if not lib:
    sys.exit("libntfs-3g not found")
P = ctypes.c_void_p
lib.ntfs_mount.restype = P
lib.ntfs_mount.argtypes = [ctypes.c_char_p, ctypes.c_ulong]
lib.ntfs_pathname_to_inode.restype = P
lib.ntfs_pathname_to_inode.argtypes = [P, P, ctypes.c_char_p]
lib.ntfs_create.restype = P
lib.ntfs_create.argtypes = [P, ctypes.c_uint32, ctypes.c_char_p, ctypes.c_uint8, ctypes.c_uint]
lib.ntfs_inode_close.argtypes = [P]
lib.ntfs_umount.argtypes = [P, ctypes.c_int]
vol = lib.ntfs_mount(img.encode(), 0x08000000)  # NTFS_MNT_EXCLUSIVE
if not vol:
    sys.exit("cannot open " + img)
root = lib.ntfs_pathname_to_inode(vol, None, b"/")
d = lib.ntfs_create(root, 0, name.encode("utf-16-le"), len(name), stat.S_IFDIR) if root else None
for ni in (d, root):
    if ni:
        lib.ntfs_inode_close(ni)
if lib.ntfs_umount(vol, 0) or not d:
    sys.exit("cannot create " + name)
PY
ntfscp -f "$img" "$work/$wim" "/sources/$wim" >/dev/null || die "ntfscp failed for \\sources\\$wim"
ntfscp -f "$img" "$work/OBMEDIA.TAG" /OBMEDIA.TAG >/dev/null || die "ntfscp failed for \\OBMEDIA.TAG"
split -b $(( chunk_mib * MIB )) -d -a 3 "$img" "$dest/MEDIA."
rm -f "$img"
[ "$(ls "$dest"/MEDIA.[0-9][0-9][0-9] | wc -l)" -eq "$n" ] || die "split produced an unexpected number of chunks"

# --- LUN 1 ---
tree_kib=$(du -sk --apparent-size "$driver" | cut -f1)
lun1_kib=$(( (tree_kib + tree_kib / 10 + 4096 + 1023) / 1024 * 1024 )) # tree + 10 % + FAT metadata, whole MiB
[ "$lun1_kib" -ge 16384 ] || lun1_kib=16384 # below 16 MiB mkfs.fat would pick FAT12
[ "$lun1_kib" -le 65536 ] || die "driver tree needs $lun1_kib KiB, the loader takes at most 65536"
mkfs.fat -C -S 512 -n OBDRIVER "$dest/DRIVER.IMG" "$lun1_kib" >/dev/null
printf 'OBDRIVER\n' > "$work/OBDRIVER.TAG"
export MTOOLS_SKIP_CHECK=1
for e in "$driver"/* "$driver"/.[!.]*; do
    [ -e "$e" ] || continue
    mcopy -i "$dest/DRIVER.IMG" -s -m -n "$e" :: || die "mcopy failed for $e"
done
mcopy -i "$dest/DRIVER.IMG" -n "$work/OBDRIVER.TAG" :: || die "mcopy failed for OBDRIVER.TAG"

# --- sums and the line G4 compares with EL2's vmsc: lines ---
crc() { python3 -I -c 'import sys,zlib
c=0
for p in sys.argv[1:]:
    with open(p,"rb") as f:
        while True:
            b=f.read(1<<20)
            if not b: break
            c=zlib.crc32(b,c)
print("%x"%c)' "$@"; }
lun0_crc=$(crc "$dest"/MEDIA.[0-9][0-9][0-9])
lun1_crc=$(crc "$dest/DRIVER.IMG")
(cd "$dest" && sha256sum MEDIA.[0-9][0-9][0-9] DRIVER.IMG > SHA256SUMS)
echo "mkmedia: copy $dest to the root of the PIXEL volume (maintainer procedure, U26)"
echo "mkmedia: lun0 ${lun0_mib}MiB chunks $n crc=0x$lun0_crc lun1 ${lun1_kib}KiB crc=0x$lun1_crc"
