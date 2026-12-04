#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# OB_GATE_IGNORE_PARENT_SLOT=1 was the 3.1 hardware-gate image's compile switch (a child discards its parent's forwarded slot, so the latch never opens). It is retired with the gate
# ids (M2): the Makefile refuses it in every profile and names the migration note; the empty-slot gate is the release profile sideloaded with `noslot` (hw-run --no-parent-slot). The
# source still carries the define (default 0) for the host tests of the discard path; (1) the Makefile refusal, (2) the define and the banner string occur only in the files and guards named
# here, (3) an image built without the flag (build/openboot.bin, when present, with its build/dbg_cfg.h) has neither the banner nor the define. Usage: check_gate_flag.sh
set -uo pipefail
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../.." && pwd)
fail=0
bad() { echo "check_gate_flag: FAIL: $*"; fail=1; }
mk() { make -C "$root/openboot" -n USE_CLANG=1 "$@" build/openboot.bin 2>&1 || true; }
for flags in "" "OB_PROFILE=release" "OB_PROFILE=release RELEASE=1" "RELEASE=1"; do
    # shellcheck disable=SC2086
    out=$(mk $flags OB_GATE_IGNORE_PARENT_SLOT=1)
    grep -q "OB_GATE_IGNORE_PARENT_SLOT is retired" <<<"$out" || bad "OB_GATE_IGNORE_PARENT_SLOT=1 is not refused with [$flags]"
    grep -q "docs-src/developers/nvme-write-gate-migration.md" <<<"$out" || bad "the refusal with [$flags] does not name the migration note"
done
# the string and the define: only where they belong
hits=$(grep -rl "parent slot IGNORED" "$root/openboot/src" "$root/openboot/Makefile" "$root/tools" 2>/dev/null | sed "s|$root/||" | sort | tr '\n' ' ')
[ "$hits" = "openboot/src/obslot_boot_hw.c " ] || bad "the banner string is in unexpected files: $hits"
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
