#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# uefi_launch.c must see the window capability the way the firmware does: with NVME_MED, BOOT_CAN_WINDOW is true (the boot target INTERNAL is not
# silently downgraded to AUTO before the window is decided), without NVME_MED or ANS_NATIVE it is false, and an unattended boot refuses without it (-3).
# Whether a boot HAS a window is decided at run time from the slot; nothing about the disk is compiled in.
# Host tests of boot_layout_target pass the flag in and cannot see this. Usage: check_boot_window.sh [uefi_launch.c path]
set -uo pipefail
here=$(cd "$(dirname "$0")" && pwd)
root=$here/../..
cc=${CC:-cc}
# The unit includes dbg/../../build/dbg_cfg.h, written by the last build (NVME_MED=1, OB_STANDALONE=1 ... of whichever image that was): the macro would
# then depend on the order of the tests (build_cfg.h, which release_gate.h reaches through el2_obhid.h, likewise). Without a path argument the check runs on a copy of the sources with empty dbg_cfg.h and build_cfg.h.
if [ -n "${1:-}" ]; then
    src=$1
else
    tmp=$(mktemp -d) || { echo "check_boot_window: FAIL mktemp"; exit 1; }
    trap 'rm -rf "$tmp"' EXIT
    mkdir -p "$tmp/openboot/build" && cp -r "$root/openboot/src" "$root/openboot/config.h" "$tmp/openboot/" && ln -s "$root/uefi" "$tmp/uefi" &&
        for h in "$root"/openboot/build/*.h; do [ -f "$h" ] && cp "$h" "$tmp/openboot/build/"; done; : > "$tmp/openboot/build/dbg_cfg.h" && : > "$tmp/openboot/build/build_cfg.h" || { echo "check_boot_window: FAIL cannot copy the sources"; exit 1; }
    src=$tmp/openboot/src/uefi_launch.c
    root_src=$tmp/openboot/src
fi
macro() { # $@ extra cc flags: the BOOT_CAN_WINDOW value
    "$cc" -E -dM "$@" -I"${root_src:-$root/openboot/src}" -I"$root/include" "$src" 2>/dev/null | sed -n 's/^#define BOOT_CAN_WINDOW //p'
}
got=$(macro -DNVME_MED)
[ "$got" = true ] || { echo "check_boot_window: FAIL with NVME_MED the unit sees BOOT_CAN_WINDOW='$got', not true"; exit 1; }
got=$(macro)
[ "$got" = false ] || { echo "check_boot_window: FAIL without NVME_MED the unit sees BOOT_CAN_WINDOW='$got', not false"; exit 1; }
grep -q 'if (!BOOT_CAN_WINDOW)' "$src" || { echo "check_boot_window: FAIL uefi_autoboot does not refuse without the window"; exit 1; }
echo "check_boot_window: PASS"
