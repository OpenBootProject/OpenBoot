#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# Link the kernel-collection-layout object (openboot-nobx-kc.macho) from the objects of a build that already ran with the same make flags, and gate it.
# The one KC link: tools/tso-kc/build.sh (the production KC) and tools/hw-run (`--kc-image`, a run's own image) both call it, so a sideloaded KC and the
# installed one come from the same steps.
#   1. the build variables and the object list from the Makefile (print_objs.mk, no Makefile edit);
#   2. the __PRELINK_INFO plist, the link with openboot-nobx-kc.ld (__TEXT_EXEC of KC_TEXT_SIZE at KC_TEXT_EXEC_OFF, the object padded to KC_OBJECT_SIZE; then check_image_layout.sh IMAGE_LAYOUT_MODE=kc);
#   3. check_el2_xn_image, check_no_gadget, check_native_dark on the KC ELF / objects;
#   4. the flat binary, R_AARCH64_RELATIVE pre-applied (preapply_rela.py), validate_kc.py --inspect, check_image_layout.sh kc mode (the layout-2 offsets and the slack).
# Usage (from openboot/): FLAGS="<the make flags of the build>" tools/tso-kc/link-kc.sh
# Output: build/tso-kc/openboot-nobx-kc.{elf,macho,map}; final line `link-kc: PASS kc=<sha256 first 12> elf=<sha256 first 12>` or `link-kc: FAIL <step>`.
set -uo pipefail
HERE=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
OB=$(CDPATH= cd -- "$HERE/../.." && pwd)
KC_LD=$HERE/openboot-nobx-kc.ld
KC_BUILD=$OB/build/tso-kc
FLAGS=${FLAGS:-}
fail() { echo "link-kc: FAIL $1"; exit 1; }
cd "$OB" || fail "cd"
mkdir -p "$KC_BUILD"
# shellcheck disable=SC2086
eval "$(make -s --no-print-directory $FLAGS -f Makefile -f tools/tso-kc/print_objs.mk print-tools | grep -E '^[A-Z]+=')" || fail "print-tools"
# shellcheck disable=SC2086
OBJS=$(make -s --no-print-directory $FLAGS -f Makefile -f tools/tso-kc/print_objs.mk print-objs) || fail "print-objs"
[ -n "$OBJS" ] || fail "no objects"
for o in $OBJS; do [ -f "$o" ] || fail "object $o missing: build first with the same flags"; done
echo "link-kc: CC=$CC LD=$LD flags: $FLAGS"
# shellcheck disable=SC2086
$CC -c "$HERE/prelink_info.S" -o "$KC_BUILD/prelink_info.o" || fail "prelink_info"
rm -f "$KC_BUILD/openboot-nobx-kc.elf" "$KC_BUILD/openboot-nobx-kc.macho"
# shellcheck disable=SC2086
$LD -T "$KC_LD" $LDFLAGS -o "$KC_BUILD/openboot-nobx-kc.elf" $OBJS "$KC_BUILD/prelink_info.o" --Map="$KC_BUILD/openboot-nobx-kc.map" || fail "link"
EL2_XN_IMAGE_GATE=1 EL2_XN_IMAGE_ELF="$KC_BUILD/openboot-nobx-kc.elf" bash ../tests/dbg_host/check_el2_xn_image.sh || fail "check_el2_xn_image"
case " $FLAGS " in
    *" DBG_GADGET=1 "*) echo "link-kc: check_no_gadget skipped: DBG_GADGET=1 (OB_LINK=oblink image, the gadget is the link)" ;;
    *) NO_GADGET_ELF="$KC_BUILD/openboot-nobx-kc.elf" bash ../tests/dbg_host/check_no_gadget.sh || fail "check_no_gadget" ;;
esac
NATIVE_DARK_OBJS="$(echo "$OBJS" | tr ' ' '\n' | grep -v 'librust\.a$' | tr '\n' ' ')" bash ../tests/dbg_host/check_native_dark.sh || fail "check_native_dark"
# shellcheck disable=SC2086
$OBJCOPY -O binary --strip-debug "$KC_BUILD/openboot-nobx-kc.elf" "$KC_BUILD/openboot-nobx-kc.macho" || fail "objcopy"
python3 "$HERE/preapply_rela.py" "$KC_BUILD/openboot-nobx-kc.elf" "$KC_BUILD/openboot-nobx-kc.macho" || fail "preapply_rela"
python3 "$HERE/validate_kc.py" --inspect --elf "$KC_BUILD/openboot-nobx-kc.elf" "$KC_BUILD/openboot-nobx-kc.macho" || fail "validate_kc"
IMAGE_LAYOUT_MODE=kc IMAGE_LAYOUT_ELF="$KC_BUILD/openboot-nobx-kc.elf" IMAGE_LAYOUT_OBJ="$KC_BUILD/openboot-nobx-kc.macho" bash ../tests/dbg_host/check_image_layout.sh || fail "check_image_layout kc"
echo "link-kc: PASS kc=$(sha256sum "$KC_BUILD/openboot-nobx-kc.macho" | cut -c1-12) elf=$(sha256sum "$KC_BUILD/openboot-nobx-kc.elf" | cut -c1-12)"
