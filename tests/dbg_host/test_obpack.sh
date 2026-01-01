#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# tools/obpack.py on an OB_IMAGE_SPAN-byte payload of 0x5a and an 8 MiB zero FD: the packed object is OB_OBJECT_SIZE bytes, verify prints its size
# and the FD crc, info prints the header, and a flipped byte, a wrong-size payload, a different FD or a package without FD are told apart.
# Last line: `test_obpack: PASS`.
set -uo pipefail
here=$(cd "$(dirname "$0")" && pwd)
obpack=$here/../../tools/obpack.py
tmp=$(mktemp -d); trap 'rm -rf "$tmp"' EXIT
fail() { echo "test_obpack: FAIL $*"; exit 1; }
op() { python3 -I "$obpack" "$@"; }

[ -f "$obpack" ] || fail "$obpack: No such file"
# the layout numbers from openboot/src/fdpkg.h; obpack.py must carry the same ones
hdr=$here/../../openboot/src/fdpkg.h
hv() { sed -n "s/^#define $1[[:space:]][[:space:]]*\(0x[0-9a-fA-F]*\).*/\1/p" "$hdr" | head -1; }
S=$(hv OB_IMAGE_SPAN); O=$(hv OB_OBJECT_SIZE); K=$(hv OB_KC_OBJECT_SIZE); P=$(hv OB_KC_PAYLOAD_OFF)
[ -n "$S" ] && [ -n "$O" ] && [ -n "$K" ] && [ -n "$P" ] || fail "layout constants not found in $hdr"
python3 -I - "$obpack" "$S" "$O" "$K" "$P" <<'PY' || fail "tools/obpack.py and openboot/src/fdpkg.h disagree on the layout"
import importlib.util, sys
spec = importlib.util.spec_from_file_location("obpack", sys.argv[1]); m = importlib.util.module_from_spec(spec); spec.loader.exec_module(m)
want = [int(v, 16) for v in sys.argv[2:]]
got = [m.IMAGE_SPAN, m.OBJECT_SIZE, m.KC_OBJECT_SIZE, m.KC_PAYLOAD_OFF]
sys.exit(0 if got == want else 1)
PY
python3 -I -c "import sys; sys.stdout.buffer.write(b'\x5a' * $S)" > "$tmp/ob.bin"
head -c 8388608 /dev/zero > "$tmp/fd.fd"
head -c $((S + 0x4000)) /dev/zero > "$tmp/big.bin"

op pack --bin "$tmp/ob.bin" --fd "$tmp/fd.fd" --payload-tag p --fd-tag f -o "$tmp/full.bin" || fail "pack"
[ "$(stat -c %s "$tmp/full.bin")" = $((O)) ] || fail "size $(stat -c %s "$tmp/full.bin")"

out=$(op verify --bin "$tmp/ob.bin" --fd "$tmp/fd.fd" "$tmp/full.bin") || fail "verify: $out"
last=$(echo "$out" | tail -n 1)
case $last in "obpack: PASS size=$(printf 0x%x $((O))) "*) ;; *) fail "verify line: $last";; esac
case $last in *"fd-crc32=0x1ad2bc45") ;; *) fail "verify crc: $last";; esac

info=$(op info "$tmp/full.bin") || fail "info"
echo "$info" | grep -q '^hdr_crc32=0x' || fail "info hdr_crc32"
echo "$info" | grep -q "^object_size=$(printf 0x%x $((O)))\$" || fail "info object_size"
echo "$info" | grep -q '^flags=0x3$' || fail "info flags"

cp "$tmp/full.bin" "$tmp/bad.bin"
printf '\xa5' | dd of="$tmp/bad.bin" bs=1 seek=$((S + 0x44000)) conv=notrunc 2>/dev/null
op verify --bin "$tmp/ob.bin" --fd "$tmp/fd.fd" "$tmp/bad.bin" > "$tmp/v.out"; rc=$?
[ $rc = 1 ] && tail -n 1 "$tmp/v.out" | grep -q '^obpack: FAIL ' || fail "flipped byte: status $rc"

op pack --bin "$tmp/big.bin" --fd "$tmp/fd.fd" --payload-tag p -o "$tmp/big.out" > /dev/null 2>&1 && fail "pack accepted a payload one page longer than the span"

head -c 8388608 /dev/zero | tr '\0' '\1' > "$tmp/fd1.fd"
op verify --bin "$tmp/ob.bin" --fd "$tmp/fd1.fd" "$tmp/full.bin" > "$tmp/v.out"; rc=$?
[ $rc = 1 ] || fail "different FD: status $rc"

# an FD package for another FD base (header sealed again) is refused
python3 -I - "$tmp/full.bin" "$tmp/otherbase.bin" "$S" <<'PY'
import struct, sys, zlib
d = bytearray(open(sys.argv[1], "rb").read())
h = int(sys.argv[3], 16)
struct.pack_into("<Q", d, h + 24, 0x10020000000)
struct.pack_into("<I", d, h + 120, zlib.crc32(bytes(d[h:h + 120])))
open(sys.argv[2], "wb").write(d)
PY
op verify --bin "$tmp/ob.bin" --fd "$tmp/fd.fd" "$tmp/otherbase.bin" > "$tmp/v.out"; rc=$?
[ $rc = 1 ] && grep -q 'fd_base' "$tmp/v.out" || fail "other FD base: status $rc"

# an FV window that does not sit inside the FD the loader checks (header sealed again) is refused
python3 -I - "$tmp/full.bin" "$tmp/otherfv.bin" "$S" <<'PY'
import struct, sys, zlib
d = bytearray(open(sys.argv[1], "rb").read())
h = int(sys.argv[3], 16)
struct.pack_into("<I", d, h + 32, 0x10000)
struct.pack_into("<I", d, h + 120, zlib.crc32(bytes(d[h:h + 120])))
open(sys.argv[2], "wb").write(d)
PY
op verify --bin "$tmp/ob.bin" --fd "$tmp/fd.fd" "$tmp/otherfv.bin" > "$tmp/v.out"; rc=$?
[ $rc = 1 ] && grep -q 'fv_off' "$tmp/v.out" || fail "other FV offset: status $rc"

# an OB_FAIL_TEST image (el2_guest.c ob_fail_test_token) is not installable: verify refuses it, with or without --bin naming it
python3 -I -c "import sys; d = bytearray(b'\x5a' * $S); d[0x1000:0x100d] = b'OBFAILTEST:4:'; sys.stdout.buffer.write(d)" > "$tmp/ft.bin"
op pack --bin "$tmp/ft.bin" --fd "$tmp/fd.fd" --payload-tag p --fd-tag f -o "$tmp/ft_full.bin" || fail "pack of a test image (packing it is allowed: test boots)"
op verify --bin "$tmp/ft.bin" --fd "$tmp/fd.fd" "$tmp/ft_full.bin" > "$tmp/v.out"; rc=$?
[ $rc = 1 ] && tail -n 1 "$tmp/v.out" | grep -q '^obpack: FAIL .*OB_FAIL_TEST' || fail "OB_FAIL_TEST image: status $rc: $(cat "$tmp/v.out")"
head -c $((S)) "$tmp/ft_full.bin" > "$tmp/ft_cut.bin"
op verify --bin "$tmp/ft_cut.bin" "$tmp/ft_full.bin" > "$tmp/v.out" 2>&1; rc=$?
[ $rc = 1 ] && grep -q 'OB_FAIL_TEST' "$tmp/v.out" || fail "OB_FAIL_TEST image, bin cut from the object: status $rc"
op verify --bin "$tmp/ob.bin" --fd "$tmp/fd.fd" "$tmp/full.bin" > /dev/null || fail "the clean image no longer verifies"

op pack --bin "$tmp/ob.bin" --payload-tag p -o "$tmp/nofd.bin" || fail "pack without fd"
op info "$tmp/nofd.bin" | grep -q '^flags=0x2$' || fail "info flags of the package without FD"
[ "$(stat -c %s "$tmp/nofd.bin")" = $((O)) ] || fail "size without FD"

# pack-kc / verify-kc: an OB_KC_OBJECT_SIZE-byte KC of 0x5a with an empty payload slot at OB_KC_PAYLOAD_OFF
python3 -I -c "import sys; b = bytearray(b'\x5a' * $K); b[$P:$P + 0x844000] = bytes(0x844000); sys.stdout.buffer.write(b)" > "$tmp/kc.macho"
op pack-kc --kc "$tmp/kc.macho" --fd "$tmp/fd.fd" --payload-tag p --fd-tag f -o "$tmp/kcfull.macho" || fail "pack-kc"
[ "$(stat -c %s "$tmp/kcfull.macho")" = $((K)) ] || fail "kc size"
out=$(op verify-kc --kc "$tmp/kc.macho" --fd "$tmp/fd.fd" "$tmp/kcfull.macho") || fail "verify-kc: $out"
case $(echo "$out" | tail -n 1) in "obpack: PASS kc size=$(printf 0x%x $((K))) "*"fd-crc32=0x1ad2bc45") ;; *) fail "verify-kc line: $out";; esac
python3 -I -c 'import sys; d = bytearray(open(sys.argv[1], "rb").read()); d[0x100] ^= 1; open(sys.argv[2], "wb").write(d)' "$tmp/kcfull.macho" "$tmp/kcbad.macho"
op verify-kc --kc "$tmp/kc.macho" "$tmp/kcbad.macho" >/dev/null && fail "verify-kc took a changed KC byte"
op pack-kc --kc "$tmp/kcfull.macho" --fd "$tmp/fd.fd" --payload-tag p -o "$tmp/twice.macho" >/dev/null && fail "pack-kc packed a filled slot"
op pack-kc --kc "$tmp/ob.bin" --fd "$tmp/fd.fd" --payload-tag p -o "$tmp/x.macho" >/dev/null && fail "pack-kc took a plain image"

# the install slot (layout 3): packed objects carry an all-zero slot; fill-slot writes one and nothing else changes
python3 -I - "$tmp/slot.bin" <<'PY'
import hashlib, struct, sys
size = 0x4000 + 32
b = bytearray(size)
b[:8] = b"OBSLOT01"
struct.pack_into("<II", b, 8, 1, size)
b[size - 32:] = hashlib.sha256(bytes(b[:size - 32])).digest()
open(sys.argv[1], "wb").write(b)
PY
op verify --empty-slot --bin "$tmp/ob.bin" --fd "$tmp/fd.fd" "$tmp/full.bin" > /dev/null || fail "pack: the slot is not empty"
op verify-kc --empty-slot --kc "$tmp/kc.macho" --fd "$tmp/fd.fd" "$tmp/kcfull.macho" > /dev/null || fail "pack-kc: the slot is not empty"
op slot-digest "$tmp/kcfull.macho" | grep -q '^slot-digest: empty ' || fail "slot-digest of an empty slot"
op fill-slot "$tmp/kcfull.macho" "$tmp/slot.bin" -o "$tmp/kcslot.macho" || fail "fill-slot (kc)"
[ "$(stat -c %s "$tmp/kcslot.macho")" = $((K)) ] || fail "fill-slot changed the size"
# only bytes inside [P + 0x4000, P + 0x44000) differ
lo=$((P + 0x4000 + 1)); hi=$((P + 0x44000))
{ cmp -l "$tmp/kcfull.macho" "$tmp/kcslot.macho" || true; } | awk -v lo=$lo -v hi=$hi '{ if ($1 < lo || $1 > hi) bad = 1; n++ } END { exit (bad || n == 0) }' || fail "fill-slot changed bytes outside the slot region (or none)"
op verify-kc --kc "$tmp/kc.macho" --fd "$tmp/fd.fd" "$tmp/kcslot.macho" > /dev/null || fail "verify-kc refused a filled slot"
op verify-kc --empty-slot --kc "$tmp/kc.macho" --fd "$tmp/fd.fd" "$tmp/kcslot.macho" > /dev/null && fail "--empty-slot passed a filled slot"
op slot-digest "$tmp/kcslot.macho" | grep -q '^slot-digest: filled ' || fail "slot-digest of a filled slot"
op fill-slot "$tmp/kcslot.macho" "$tmp/slot.bin" -o "$tmp/twice2.macho" > /dev/null && fail "fill-slot filled a filled slot"
op fill-slot "$tmp/full.bin" "$tmp/slot.bin" -o "$tmp/rawslot.bin" || fail "fill-slot (raw)"
op verify --bin "$tmp/ob.bin" --fd "$tmp/fd.fd" "$tmp/rawslot.bin" > /dev/null || fail "verify refused a filled raw slot"
head -c $((0x40001)) /dev/zero > "$tmp/slot_big.bin"
op fill-slot "$tmp/full.bin" "$tmp/slot_big.bin" -o "$tmp/x1.bin" > /dev/null && fail "fill-slot took a slot over 0x40000 bytes"
printf 'garbage' > "$tmp/slot_junk.bin"
op fill-slot "$tmp/full.bin" "$tmp/slot_junk.bin" -o "$tmp/x2.bin" > /dev/null && fail "fill-slot took a malformed slot"
# a v1 (layout 2) package header is refused: version 1 with a CRC over 112 bytes at offset 112
python3 -I - "$tmp/full.bin" "$tmp/v1.bin" "$S" <<'PY'
import struct, sys, zlib
d = bytearray(open(sys.argv[1], "rb").read()); h = int(sys.argv[3], 16)
struct.pack_into("<I", d, h + 8, 1)
d[h + 112:h + 124] = bytes(12)
struct.pack_into("<I", d, h + 112, zlib.crc32(bytes(d[h:h + 112])))
open(sys.argv[2], "wb").write(d)
PY
op fill-slot "$tmp/v1.bin" "$tmp/slot.bin" -o "$tmp/x3.bin" > /dev/null && fail "fill-slot took a v1 package"
echo "test_obpack: PASS"
