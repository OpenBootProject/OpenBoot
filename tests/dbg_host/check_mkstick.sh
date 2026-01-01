#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# tools/mkstick.sh on a synthetic source tree (3 MiB install.wim) and driver dir, a fake UEFI:NTFS FAT image and a 2 MiB pattern: the image is a GPT disk
# (partition 1 NTFS with the media tree and the UNSPLIT install.wim, partition 2 the FAT loader image), the NTFS partition carries our files and no
# OBMEDIA, the pattern is the documented shake_256 stream, verify.cmd has the CRLF gate lines, bad arguments fail, and the script never touches a device.
# A missing tool is a SKIP (mkstick.sh exits 3), not a pass.
# Usage: check_mkstick.sh [mkstick.sh path]
set -uo pipefail
here=$(cd "$(dirname "$0")" && pwd)
script=${1:-$here/../../tools/mkstick.sh}
[ -f "$script" ] || { echo "check_mkstick: FAIL $script missing"; exit 1; }
PATH=$PATH:/usr/sbin:/sbin
tools=${OPENBOOT_FSTOOLS:-/tmp/openboot/fstools}
mtools=${OPENBOOT_MTOOLS:-/tmp/openboot/mtools/usr/bin}
export LD_LIBRARY_PATH=$tools/libntfs-3g89t64/usr/lib/x86_64-linux-gnu${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}
PATH=$tools/ntfs-3g/usr/bin:$tools/ntfs-3g/usr/sbin:$mtools:$PATH
for t in ntfsls ntfscat mdir mcopy mkfs.fat python3 sha256sum; do
    command -v "$t" >/dev/null || { echo "check_mkstick: SKIP $t"; exit 0; }
done
tmp=$(mktemp -d); trap 'rm -rf "$tmp"' EXIT
fail() { echo "check_mkstick: FAIL $*"; exit 1; }

mkdir -p "$tmp/src/efi/boot" "$tmp/src/sources" "$tmp/drv" "$tmp/extra" "$tmp/out" "$tmp/out2"
echo b > "$tmp/src/bootmgr"; echo e > "$tmp/src/efi/boot/bootaa64.efi"; echo w > "$tmp/src/sources/boot.wim"
head -c 3145728 /dev/urandom > "$tmp/src/sources/install.wim"
echo cmd > "$tmp/drv/install.cmd"; echo inf > "$tmp/drv/obans.inf"; echo keep > "$tmp/extra/install-test.sh"
truncate -s 1M "$tmp/shim.img"; mkfs.fat -F 12 -n UEFI_NTFS "$tmp/shim.img" >/dev/null
echo loader > "$tmp/loader.efi"
MTOOLS_SKIP_CHECK=1 mmd -i "$tmp/shim.img" ::/EFI ::/EFI/BOOT && MTOOLS_SKIP_CHECK=1 mcopy -i "$tmp/shim.img" "$tmp/loader.efi" ::/EFI/BOOT/BOOTAA64.EFI || fail "cannot build the fake loader image"

run() { bash "$script" --src-dir "$tmp/src" --driver "$tmp/drv" --uefi-ntfs "$tmp/shim.img" --extra-dir "$tmp/extra" --out "$1" --pattern-mib 2 --free-mib 8; }
out=$(run "$tmp/out" 2>"$tmp/err" | tail -n 1); rc=${PIPESTATUS[0]}
[ "$rc" = 3 ] && { echo "check_mkstick: SKIP $(tail -n 1 "$tmp/err")"; exit 0; }
[ "$rc" = 0 ] || { cat "$tmp/err"; fail "mkstick exited $rc"; }
img=$tmp/out/stick.img
[[ $out =~ ^mkstick:\ image\ [0-9]+MiB\ ntfs\ [0-9]+MiB\ install\.wim\ 3145728\ bytes\ pattern\ sha256\ [0-9a-f]{64}\ files\ [0-9]+$ ]] || fail "last line: $out"
[ -f "$img" ] && [ ! -e "$tmp/out/STICK" ] || fail "no stick.img, or a STICK dir"

# partition table: GPT, NTFS data first (1 MiB aligned, as the carrier profiles), the FAT loader image second; the data partition is cut out for reading
python3 -I - "$img" "$tmp/part1.img" "$tmp/part2.img" <<'PY' || fail "partition table"
import struct, sys
img, out1, out2 = sys.argv[1:]
f = open(img, "rb")
f.seek(512); hdr = f.read(92)
assert hdr[:8] == b"EFI PART", "no GPT header"
assert hdr[72:80] == struct.pack("<Q", 2) and hdr[80:84] == struct.pack("<I", 128), "entries"
f.seek(1024); e = [f.read(128) for _ in range(3)]
assert e[2] == bytes(128), "more than two partitions"
types = [x[:16].hex() for x in e[:2]]
assert types[0] == "a2a0d0ebe5b9334487c068b6b72699c7", "partition 1 is not basic data"   # EBD0A0A2-B9E5-4433-87C0-68B6B72699C7
assert types[1] == "28732ac11ff8d211ba4b00a0c93ec93b", "partition 2 is not an ESP"       # C12A7328-F81F-11D2-BA4B-00A0C93EC93B
(s1, e1), (s2, e2) = [struct.unpack("<QQ", x[32:48]) for x in e[:2]]
assert s1 == 2048 and s2 > e1, "order or alignment"
for out, s, e_ in ((out1, s1, e1), (out2, s2, e2)):
    f.seek(s * 512); open(out, "wb").write(f.read((e_ - s + 1) * 512))
PY
want_wim=$(sha256sum < "$tmp/src/sources/install.wim")
[ "$(ntfscat "$tmp/part1.img" /sources/install.wim | sha256sum)" = "$want_wim" ] || fail "install.wim in the NTFS partition differs from the source"
for p in efi/boot/bootaa64.efi sources/boot.wim bootmgr obans/install.cmd obans/obans.inf OBPT.TAG OBDRIVER.TAG obpt/pattern.bin obpt/pattern.sha256 obpt/verify.cmd install-test.sh; do
    ntfscat "$tmp/part1.img" "/$p" >/dev/null 2>&1 || fail "NTFS partition lacks $p"
done
ntfsls "$tmp/part1.img" /sources | grep -Eiq 'swm' && fail "NTFS partition carries a split wim"
ntfsls "$tmp/part1.img" | grep -iq OBMEDIA && fail "NTFS partition carries OBMEDIA"
[ "$(MTOOLS_SKIP_CHECK=1 mtype -i "$tmp/part2.img" ::/EFI/BOOT/BOOTAA64.EFI 2>/dev/null)" = loader ] || fail "partition 2 is not the loader image"
[ "$(ntfscat "$tmp/part1.img" /OBPT.TAG | head -n 1 | tr -d '\r')" = OBPT-STICK-1 ] || fail "OBPT.TAG"
ntfscat "$tmp/part1.img" /obpt/pattern.bin > "$tmp/pattern.bin"
[ "$(stat -c %s "$tmp/pattern.bin")" = 2097152 ] || fail "pattern.bin size"
echo "$(ntfscat "$tmp/part1.img" /obpt/pattern.sha256 | cut -d' ' -f1)  $tmp/pattern.bin" | sha256sum -c >/dev/null || fail "pattern.sha256"
python3 -I - "$tmp/pattern.bin" <<'PY' || fail "pattern.bin differs from the documented stream"
import hashlib, sys
want = b"".join(hashlib.shake_256(b"OBPT-PATTERN-1" + k.to_bytes(4, "little")).digest(1 << 20) for k in range(2))
sys.exit(0 if open(sys.argv[1], "rb").read() == want else 1)
PY
ntfscat "$tmp/part1.img" /obpt/verify.cmd > "$tmp/verify.cmd"
for m in 'OBPT: drive' 'OBPT: copy-start' 'OBPT: copy-end' 'OBPT: sha256 OK' 'OBPT: wiminfo rc=' 'OBPT: done' 'sources\\install.wim'; do
    grep -q "$m" "$tmp/verify.cmd" || fail "verify.cmd lacks '$m'"
done
grep -q 'swm' "$tmp/verify.cmd" && fail "verify.cmd still names a split wim"
[ "$(grep -c $'\r$' "$tmp/verify.cmd")" = "$(wc -l < "$tmp/verify.cmd")" ] || fail "verify.cmd is not CRLF"
out2=$(run "$tmp/out2" 2>/dev/null | tail -n 1) || fail "second run failed"
[ "${out##* pattern sha256 }" = "${out2##* pattern sha256 }" ] || fail "pattern is not deterministic"

bad() { bash "$script" --src-dir "$tmp/src" --driver "$tmp/drv" --uefi-ntfs "$tmp/shim.img" --out "$tmp/out" "$@" >/dev/null 2>&1 && fail "accepted: $*"; }
bad --out /dev/null
bad --uefi-ntfs "$tmp/loader.efi"      # not a FAT image holding EFI/BOOT/BOOTAA64.EFI
bad --pattern-mib 0
mkdir "$tmp/clash"; mkdir "$tmp/clash/sources"; bad --extra-dir "$tmp/clash"   # an extra name that is already in the media tree
bash "$script" --src-dir "$tmp/src" --driver /nonexistent --uefi-ntfs "$tmp/shim.img" --out "$tmp/out" >/dev/null 2>&1 && fail "accepted a missing driver dir"
grep -Eq '\b(dd|mount|sudo|losetup)\b' "$script" && fail "mkstick.sh names a device tool"
echo "check_mkstick: PASS"
