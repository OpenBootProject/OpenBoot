#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# OB_GATE_IGNORE_PARENT_SLOT=1 is the 3.1 hardware-gate image's switch (a child discards its parent's forwarded slot, so the latch never opens). It must not be able to
# reach an installable object: (1) the Makefile refuses it without OB_DUAL_ENFORCE=1 / a gate id and with RELEASE=1 or OB_PROFILE=release; (2) the define and the banner
# string occur only in the files and guards named here; (3) an image built without the flag (build/openboot.bin, when present, with its build/dbg_cfg.h) has neither the
# banner nor the define. Usage: check_gate_flag.sh
set -uo pipefail
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../.." && pwd)
fail=0
bad() { echo "check_gate_flag: FAIL: $*"; fail=1; }
mk() { make -C "$root/openboot" -n USE_CLANG=1 "$@" build/openboot.bin 2>&1 || true; }
ok_flags="NVME_NO_WRITE=0 NVME_WRITE_GATE=x NVME_WLATCH=1 OB_DUAL_ENFORCE=1"
# shellcheck disable=SC2086
if grep -q "OB_GATE_IGNORE_PARENT_SLOT=1 is\|OB_GATE_IGNORE_PARENT_SLOT=1 needs" <<<"$(mk $ok_flags OB_GATE_IGNORE_PARENT_SLOT=1)"; then bad "the valid gate configuration is refused"; fi
# shellcheck disable=SC2086
grep -q "refused with RELEASE=1" <<<"$(mk $ok_flags OB_GATE_IGNORE_PARENT_SLOT=1 RELEASE=1)" || bad "RELEASE=1 does not refuse the flag"
# shellcheck disable=SC2086
grep -q "refused with OB_PROFILE=release" <<<"$(mk $ok_flags OB_GATE_IGNORE_PARENT_SLOT=1 OB_PROFILE=release)" || bad "OB_PROFILE=release does not refuse the flag"
grep -q "needs OB_DUAL_ENFORCE=1" <<<"$(mk NVME_NO_WRITE=0 NVME_WRITE_GATE=x NVME_WLATCH=1 OB_GATE_IGNORE_PARENT_SLOT=1)" || bad "the flag is accepted without OB_DUAL_ENFORCE=1"
grep -q "needs NVME_WRITE_GATE" <<<"$(mk NVME_NO_WRITE=0 NVME_WLATCH=1 OB_DUAL_ENFORCE=1 OB_GATE_IGNORE_PARENT_SLOT=1)" || bad "the flag is accepted without a gate id"
# the string and the define: only where they belong
hits=$(grep -rl "parent slot IGNORED" "$root/openboot/src" "$root/openboot/Makefile" "$root/tools" 2>/dev/null | sed "s|$root/||" | sort | tr '\n' ' ')
[ "$hits" = "openboot/src/obslot_boot_hw.c tools/build_dual_gate_image.sh " ] || bad "the banner string is in unexpected files: $hits"
grep -B2 "parent slot IGNORED" "$root/openboot/src/obslot_boot_hw.c" | grep -q "^#if OB_GATE_IGNORE_PARENT_SLOT" || bad "the banner is not under #if OB_GATE_IGNORE_PARENT_SLOT"
n=$(grep -rn "OB_GATE_IGNORE_PARENT_SLOT" "$root/openboot/src" | grep -v "obslot_boot\.\(c\|h\)\|obslot_boot_hw\.c" | wc -l)
[ "$n" = 0 ] || bad "the flag is used outside obslot_boot.[ch] / obslot_boot_hw.c"
# an image built without it
img=$root/openboot/build/openboot.bin
cfg=$root/openboot/build/dbg_cfg.h
if [ -f "$img" ] && [ -f "$cfg" ] && ! grep -q "OB_GATE_IGNORE_PARENT_SLOT" "$cfg"; then
    s=$(strings "$img")
    grep -q "parent slot IGNORED" <<<"$s" && bad "an image built without the flag carries the banner"
fi
[ $fail = 0 ] && echo "check_gate_flag: PASS"
exit $fail
