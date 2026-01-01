#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# uefi_launch.c must see the vANS window and the ESP GUID configuration the way the firmware does: with NVME_MED, BOOT_HAVE_WINDOW is true (the boot
# target INTERNAL is not silently downgraded to AUTO), without NVME_MED it is false, and an unattended boot refuses without it (-3).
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
macro() { # $@ extra cc flags: the BOOT_HAVE_WINDOW value
    "$cc" -E -dM "$@" -I"${root_src:-$root/openboot/src}" -I"$root/include" "$src" 2>/dev/null | sed -n 's/^#define BOOT_HAVE_WINDOW //p'
}
got=$(macro -DNVME_MED)
[ "$got" = true ] || { echo "check_boot_window: FAIL with NVME_MED the unit sees BOOT_HAVE_WINDOW='$got', not true (nvme_window_cfg.h not included?)"; exit 1; }
got=$(macro)
[ "$got" = false ] || { echo "check_boot_window: FAIL without NVME_MED the unit sees BOOT_HAVE_WINDOW='$got', not false"; exit 1; }
grep -q 'if (!BOOT_HAVE_WINDOW)' "$src" || { echo "check_boot_window: FAIL uefi_autoboot does not refuse without the window"; exit 1; }
echo "check_boot_window: PASS"
