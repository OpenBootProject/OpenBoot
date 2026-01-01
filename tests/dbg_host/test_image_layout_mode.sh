#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# check_image_layout.sh: an unknown IMAGE_LAYOUT_MODE fails, installed and kc mode never skip, a failed mktemp stops it. Sizes from openboot/src/fdpkg.h (layout 2).
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
CHK=$HERE/check_image_layout.sh
T=$(mktemp -d) && [ -d "$T" ] || { echo "test_image_layout_mode: FAIL mktemp"; exit 1; }
trap 'rm -rf "$T"' EXIT
fails=0
fail() { echo "test_image_layout_mode: FAIL $1"; fails=$((fails + 1)); }

hv() { sed -n "s/^#define $1[[:space:]][[:space:]]*\(0x[0-9a-fA-F]*\).*/\1/p" "$HERE/../../openboot/src/fdpkg.h" | head -1; }
SPAN=$(($(hv OB_IMAGE_SPAN))); OBJ=$(($(hv OB_OBJECT_SIZE))); KC=$(($(hv OB_KC_OBJECT_SIZE)))
truncate -s $OBJ "$T/good.obj"; printf OBFDPKG1 | dd of="$T/good.obj" bs=1 seek=$SPAN conv=notrunc 2> /dev/null
printf '#!/bin/sh\necho "0000000000000000 T _base"\necho "%016x D _end"\n' $SPAN > "$T/fakenm"; chmod +x "$T/fakenm"
truncate -s $KC "$T/good.kc"; truncate -s $((KC - 0x4000)) "$T/short.kc"
: > "$T/fake.elf"

run() { out=$("$@" 2>&1); rc=$?; }

# unknown mode values fail, naming the value, and print no PASS
for m in bogus Installed instaled; do
  run env IMAGE_LAYOUT_MODE=$m bash "$CHK"
  [ $rc -ne 0 ] && echo "$out" | grep -q "FAIL.*$m" && ! echo "$out" | grep -q PASS || fail "mode '$m' rc=$rc: $out"
done

# installed mode with the pieces present passes (fake nm, so no real ELF is needed)
run env IMAGE_LAYOUT_MODE=installed IMAGE_LAYOUT_OBJ="$T/good.obj" IMAGE_LAYOUT_ELF="$T/fake.elf" NM="$T/fakenm" bash "$CHK"
[ $rc -eq 0 ] && echo "$out" | tail -1 | grep -q 'PASS mode=installed' || fail "installed good rc=$rc: $out"

# installed mode: missing ELF, missing nm are FAIL, not SKIP
run env IMAGE_LAYOUT_MODE=installed IMAGE_LAYOUT_OBJ="$T/good.obj" IMAGE_LAYOUT_ELF="$T/none.elf" NM="$T/fakenm" bash "$CHK"
[ $rc -ne 0 ] && echo "$out" | tail -1 | grep -q 'FAIL' || fail "installed missing ELF rc=$rc: $out"
run env IMAGE_LAYOUT_MODE=installed IMAGE_LAYOUT_OBJ="$T/good.obj" IMAGE_LAYOUT_ELF="$T/fake.elf" NM="$T/no-such-nm" bash "$CHK"
[ $rc -ne 0 ] && echo "$out" | tail -1 | grep -q 'FAIL' || fail "installed missing nm rc=$rc: $out"

# kc mode: missing ELF is FAIL, not SKIP; a KC object of the wrong size fails before the ELF is read
run env IMAGE_LAYOUT_MODE=kc IMAGE_LAYOUT_ELF="$T/none.elf" NM="$T/fakenm" bash "$CHK"
[ $rc -ne 0 ] && echo "$out" | tail -1 | grep -q 'FAIL' || fail "kc missing ELF rc=$rc: $out"
run env IMAGE_LAYOUT_MODE=kc IMAGE_LAYOUT_OBJ="$T/short.kc" IMAGE_LAYOUT_ELF="$T/fake.elf" NM="$T/fakenm" bash "$CHK"
[ $rc -ne 0 ] && echo "$out" | tail -1 | grep -q 'FAIL the KC object is' || fail "kc short object rc=$rc: $out"
run env IMAGE_LAYOUT_MODE=kc IMAGE_LAYOUT_OBJ="$T/good.kc" IMAGE_LAYOUT_ELF="$T/fake.elf" NM="$T/fakenm" bash "$CHK"
[ $rc -ne 0 ] && echo "$out" | tail -1 | grep -q 'not in the KC image' || fail "kc ELF without the KC symbols rc=$rc: $out"

# legacy mode keeps its SKIP, and FAIL under the gate
run env IMAGE_LAYOUT_ELF="$T/none.elf" NM="$T/fakenm" bash "$CHK"
[ $rc -eq 0 ] && echo "$out" | tail -1 | grep -q 'SKIP' || fail "legacy missing ELF rc=$rc: $out"
run env IMAGE_LAYOUT_GATE=1 IMAGE_LAYOUT_ELF="$T/none.elf" NM="$T/fakenm" bash "$CHK"
[ $rc -ne 0 ] || fail "legacy gate missing ELF rc=$rc: $out"

# a failed mktemp stops the script before it writes anything
run env TMPDIR="$T/no/such/dir" IMAGE_LAYOUT_ELF="$T/none.elf" NM="$T/fakenm" bash "$CHK"
[ $rc -ne 0 ] && echo "$out" | grep -q 'check_image_layout: FAIL mktemp' || fail "mktemp failure rc=$rc: $out"

[ $fails -eq 0 ] || exit 1
echo "test_image_layout_mode: PASS"
