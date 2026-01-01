#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# Builds the USB passthrough install stick as a disk image file, the way Rufus lays out an NTFS + UEFI stick, without root and without touching a device:
#   <out>/stick.img  GPT, 1 MiB aligned: partition 1 = NTFS "PIXEL" with the Windows media tree (UNSPLIT sources\install.wim), obans\ (the --driver tree),
#                    OBPT.TAG, OBDRIVER.TAG, obpt\pattern.bin + pattern.sha256 (integrity pattern) + verify.cmd, and the --extra-dir files at the root;
#                    partition 2 = the --uefi-ntfs FAT image (UEFI:NTFS loader, \EFI\BOOT\BOOTAA64.EFI), copied as it is.
# The firmware has no NTFS driver: BDS starts the loader from partition 2 and the loader reads \efi\boot\bootaa64.efi (Windows Boot Manager) from partition 1.
# Last line: "mkstick: image <MiB>MiB ntfs <MiB>MiB install.wim <bytes> bytes pattern sha256 <hex> files <n>".
# Putting stick.img on the carrier gadget is the maintainer's procedure (the file-carrier tool, "The Windows install stick"); this script never writes it.
# Tools: mkntfs + ntfs_populate (+ libntfs-3g), sgdisk, mtools (mdir), python3, sha256sum, 7z (7zz) or xorriso (only with --iso). Missing tool: exit 3.
# ntfs-3g and mtools come from efi/tests/fetch_fs_tools.sh (OPENBOOT_FSTOOLS, default /tmp/openboot/fstools) and OPENBOOT_MTOOLS (default /tmp/openboot/mtools/usr/bin).
set -euo pipefail
PATH=$PATH:/usr/sbin:/sbin # sgdisk and mkntfs live there and a non-root PATH lacks it
tools=${OPENBOOT_FSTOOLS:-/tmp/openboot/fstools}
PATH=$tools:$tools/ntfs-3g/usr/sbin:$tools/ntfs-3g/usr/bin:${OPENBOOT_MTOOLS:-/tmp/openboot/mtools/usr/bin}:$PATH
export LD_LIBRARY_PATH=$tools/libntfs-3g89t64/usr/lib/x86_64-linux-gnu${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}

usage() { echo "usage: $0 (--iso <Win11 ARM64 ISO> | --src-dir <tree>) --driver <dir> --uefi-ntfs <FAT image> --out <dir> [--extra-dir <dir>] [--pattern-mib 256] [--free-mib 1024]" >&2; exit 2; }
die() { echo "mkstick: $*" >&2; exit 1; }

iso= src= driver= loader= out= extra= pattern_mib=256 free_mib=1024
while [ $# -gt 0 ]; do
    [ $# -ge 2 ] || usage
    case $1 in
        --iso) iso=$2 ;;
        --src-dir) src=$2 ;;
        --driver) driver=$2 ;;
        --uefi-ntfs) loader=$2 ;;
        --out) out=$2 ;;
        --extra-dir) extra=$2 ;;
        --pattern-mib) pattern_mib=$2 ;;
        --free-mib) free_mib=$2 ;;
        *) usage ;;
    esac
    shift 2
done
{ [ -n "$iso" ] || [ -n "$src" ]; } && { [ -z "$iso" ] || [ -z "$src" ]; } && [ -n "$driver" ] && [ -n "$loader" ] && [ -n "$out" ] || usage
[[ $pattern_mib =~ ^[1-9][0-9]*$ ]] && [ "$pattern_mib" -le 4000 ] || die "--pattern-mib must be 1..4000"
[[ $free_mib =~ ^[0-9]+$ ]] || die "--free-mib must be a number"
[ -z "$iso" ] || [ -f "$iso" ] || die "no such ISO: $iso"
[ -z "$src" ] || [ -d "$src" ] || die "no such source tree: $src"
[ -d "$driver" ] || die "no such driver directory: $driver"
[ -z "$extra" ] || [ -d "$extra" ] || die "no such extra directory: $extra"
[ -f "$loader" ] || die "no such UEFI:NTFS image: $loader"
[ -d "$out" ] && [ ! -b "$out" ] && [ ! -c "$out" ] || die "--out must be an existing directory"
need() { command -v "$1" >/dev/null || { echo "mkstick: missing tool $1" >&2; exit 3; }; }
for t in mkntfs ntfs_populate sgdisk mdir mtype python3 sha256sum; do need "$t"; done
sevenz=; for t in 7z 7zz; do if command -v "$t" >/dev/null; then sevenz=$t; break; fi; done
[ -z "$iso" ] || command -v xorriso >/dev/null || [ -n "$sevenz" ] || { echo "mkstick: missing tool xorriso or 7z (7zz)" >&2; exit 3; }

MIB=1048576
loader_bytes=$(stat -c %s "$loader")
[ $((loader_bytes % 512)) -eq 0 ] && [ "$loader_bytes" -gt 0 ] || die "$loader is not a whole number of 512-byte sectors"
MTOOLS_SKIP_CHECK=1 mdir -i "$loader" ::/EFI/BOOT/BOOTAA64.EFI >/dev/null 2>&1 || die "$loader is not a FAT image holding \\EFI\\BOOT\\BOOTAA64.EFI"

img=$out/stick.img
work=$(mktemp -d "$out/.mkstick.XXXXXX"); trap 'rc=$?; rm -rf "$work"; [ "$rc" -eq 0 ] || rm -f "$img"' EXIT
rm -f "$img"

if [ -n "$iso" ]; then
    src=$work/iso
    mkdir "$src"
    # xorriso reads only the ISO 9660/Joliet view; a Microsoft ISO is UDF-only there, so 7z is preferred
    if [ -n "$sevenz" ]; then
        "$sevenz" x -y -o"$src" "$iso" >/dev/null 2>&1 || die "cannot extract $iso (damaged ISO?)"
    else
        xorriso -osirrox on -joliet on -indev "$iso" -extract / "$src" >/dev/null 2>&1 || die "cannot extract $iso (damaged ISO?)"
    fi
fi
[ -f "$src/sources/install.wim" ] || die "no sources/install.wim in the source tree"
wim_bytes=$(stat -c %s "$src/sources/install.wim")

# our files, laid over the media tree at the root of the NTFS partition
over=$work/over
mkdir "$over"
[ -z "$extra" ] || cp -a "$extra"/. "$over"/
for n in obans obpt OBPT.TAG OBDRIVER.TAG; do [ ! -e "$over/$n" ] || die "--extra-dir uses the reserved name $n"; done
clash=$(comm -12 <(ls -A "$src" | tr A-Z a-z | sort) <(ls -A "$over" | tr A-Z a-z | sort) || true)
[ -z "$clash" ] || die "--extra-dir names are already in the media tree: $clash"
mkdir "$over/obans" "$over/obpt"
cp -a "$driver"/. "$over/obans/"
printf 'OBPT-STICK-1\r\n' > "$over/OBPT.TAG"
printf 'OBDRIVER\r\n' > "$over/OBDRIVER.TAG"

python3 -I - "$over/obpt/pattern.bin" "$pattern_mib" <<'PY'
import hashlib, sys
with open(sys.argv[1], "wb") as f:
    for k in range(int(sys.argv[2])):
        f.write(hashlib.shake_256(b"OBPT-PATTERN-1" + k.to_bytes(4, "little")).digest(1 << 20))
PY
pattern_sha=$(sha256sum "$over/obpt/pattern.bin" | cut -d' ' -f1)
echo "$pattern_sha  pattern.bin" > "$over/obpt/pattern.sha256"

# Run in WinPE (Shift+F10): finds the stick by OBPT.TAG, times a read of the pattern, checks its SHA-256, then asks DISM to read the image.
sed 's/$/\r/' > "$over/obpt/verify.cmd" <<'CMD'
@echo off
setlocal
set LOOPS=%1
if "%LOOPS%"=="" set LOOPS=1
set X=
for %%d in (C D E F G H I J K L M N O P Q R S T U V W X Y Z) do if exist %%d:\OBPT.TAG set X=%%d
if "%X%"=="" echo OBPT: no drive with OBPT.TAG& exit /b 1
echo OBPT: drive %X%:
echo OBPT: copy-start %TIME%
copy /b %X%:\obpt\pattern.bin NUL >NUL
echo OBPT: copy-end %TIME%
for /f "tokens=1" %%h in (%X%:\obpt\pattern.sha256) do set WANT=%%h
set N=0
:hash
certutil -hashfile %X%:\obpt\pattern.bin SHA256 | findstr /i /c:"%WANT%" >NUL
if errorlevel 1 (echo OBPT: sha256 MISMATCH) else (echo OBPT: sha256 OK)
set /a N+=1
if %N% LSS %LOOPS% goto hash
dism /Get-WimInfo /WimFile:%X%:\sources\install.wim /index:1 >NUL
echo OBPT: wiminfo rc=%ERRORLEVEL%
echo OBPT: done
CMD

# NTFS partition: tree + our files + free room + 5 % + 16 MiB of NTFS metadata, whole MiB
used=$(( $(du -sb "$src" | cut -f1) + $(du -sb "$over" | cut -f1) ))
ntfs_mib=$(( (used + used / 20 + MIB - 1) / MIB + free_mib + 16 ))
shim_mib=$(( (loader_bytes + MIB - 1) / MIB ))
data=$work/data.img
truncate -s "$((ntfs_mib * MIB))" "$data"
# -p/-H/-S: hidden sectors 2048 (the partition starts at 1 MiB) and the CHS geometry the carrier profiles use
mkntfs -F -Q -q -L PIXEL -p 2048 -H 255 -S 63 "$data" >/dev/null 2>&1 || die "mkntfs failed"
ntfs_populate "$data" "$src" || die "copying the media tree into NTFS failed"
ntfs_populate "$data" "$over" || die "copying our files into NTFS failed"

p1_start=2048
p2_start=$(( p1_start + ntfs_mib * MIB / 512 ))
truncate -s "$(( (1 + ntfs_mib + shim_mib + 1) * MIB ))" "$img"
sgdisk -n "1:$p1_start:+$(( ntfs_mib * MIB / 512 ))" -t 1:0700 -c 1:PIXEL \
       -n "2:$p2_start:+$(( loader_bytes / 512 ))" -t 2:EF00 -c 2:UEFI_NTFS "$img" >/dev/null || die "sgdisk failed"
python3 -I - "$img" "$data" "$((p1_start * 512))" "$loader" "$((p2_start * 512))" <<'PY'
import sys
img, data, off1, loader, off2 = sys.argv[1], sys.argv[2], int(sys.argv[3]), sys.argv[4], int(sys.argv[5])
with open(img, "r+b") as out:
    for path, off in ((data, off1), (loader, off2)):
        with open(path, "rb") as src:
            pos = 0
            while True:
                block = src.read(8 << 20)
                if not block:
                    break
                if block.count(0) != len(block):  # all-zero blocks stay holes
                    out.seek(off + pos)
                    out.write(block)
                pos += len(block)
PY

files=$(( $(find "$src" -type f | wc -l) + $(find "$over" -type f | wc -l) ))
echo "mkstick: put $img on the carrier gadget's backing image (maintainer procedure)"
echo "mkstick: image $(( $(stat -c %s "$img") / MIB ))MiB ntfs ${ntfs_mib}MiB install.wim $wim_bytes bytes pattern sha256 $pattern_sha files $files"
