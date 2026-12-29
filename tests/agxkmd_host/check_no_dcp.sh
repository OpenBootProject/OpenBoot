#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# DCP address guard (plan T11): the never-send list as a source rule. Nothing under win/gpu/agxkmd and shared/agx, except core/agx_fb.h, may spell the display
# bases or a display-coprocessor operation. Build products (out/, obj/) are not source and are skipped.
# This guard is a floor, not the rule (final-review L-7, README (b)): display_shutdown, pmgr_reset, set_power, AP_PWR_STATE and a leading-zero
# spelling of the disp0 base are not tokens, and the exemption covers all of core/agx_fb.h. The never-send list in the README is the rule.
# A grep that cannot run (missing root, unreadable file) is a failure, never a pass. CHECK_NO_DCP_ROOT overrides the root for the self-test.
set -u
here=$(cd "$(dirname "$0")" && pwd)
root="${CHECK_NO_DCP_ROOT:-$here/../../win/gpu/agxkmd}"
# the part of the core that the firmware compiles too; the self-test sets only the root above
shared=()
[ -n "${CHECK_NO_DCP_ROOT:-}" ] || shared=("$here/../../shared/agx")
pat='0x488000000|0x48ae00000|48ae|set_surface|dcp_init|swap_|dart_'
if [ ! -d "$root" ]; then
    echo "check_no_dcp: FAIL (root is not a directory: $root)"
    exit 1
fi
# AVD-WDDM.md B1: the video decoder (avd/ and its glue wddm/agx_wavd.c) programs its own IOMMU dart-avd0 (the "dart_" token); it is no display path and
# sends nothing to the DCP, so it is outside this guard. Everything else under the root is scanned as before.
out=$(grep -rniE --binary-files=without-match --exclude-dir=out --exclude-dir=obj --exclude-dir=avd --exclude=agx_wavd.c -e "$pat" "$root" "${shared[@]}" 2>&1)
rc=$?
if [ $rc -eq 0 ]; then
    # the one exempt file is core/agx_fb.h under the root, matched by full path prefix
    bad=$(printf '%s\n' "$out" | grep -v -F -e "$root/core/agx_fb.h:")
    if [ -n "$bad" ]; then
        echo "check_no_dcp: FAIL"
        echo "$bad"
        exit 1
    fi
elif [ $rc -ne 1 ]; then
    echo "check_no_dcp: FAIL (grep rc=$rc)"
    printf '%s\n' "$out"
    exit 1
fi
echo "check_no_dcp: ok"
