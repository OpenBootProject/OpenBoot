#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# The H2-INIT6 black-panel guard: the bring-up/teardown code (core/agx_bringup.[ch], core/agx_power.c,
# wddm/agx_wddm.c) must never touch the display coprocessor or a display register - the StartDevice and
# failure-transition paths run while WinPE owns the panel, and the read-only investigation proved a
# display-side effect there blanks the screen (the fix is caps-only: HybridDiscrete=1, see
# tests/agxkmd_host/check_init6_caps.sh). This is the focused layer over exactly those files; the
# repo-wide floor stays tests/agxkmd_host/check_no_dcp.sh. A grep that cannot run is a failure, never a pass.
set -u
here=$(cd "$(dirname "$0")" && pwd)
top=$(cd "$here/../.." && pwd)
files="$top/win/gpu/agxkmd/core/agx_bringup.c $top/win/gpu/agxkmd/core/agx_bringup.h $top/win/gpu/agxkmd/core/agx_power.c $top/win/gpu/agxkmd/wddm/agx_wddm.c"
pat='0x488000000|0x48ae00000|48ae|set_surface|dcp_init|swap_|display_shutdown|pmgr_reset|dart_'
rc=0
out=$(grep -niE -e "$pat" $files 2>&1)
grc=$?
if [ $grc -eq 0 ]; then
    echo "check_init6_display_guard: FAIL"
    echo "$out"
    rc=1
elif [ $grc -ne 1 ]; then
    echo "check_init6_display_guard: FAIL (grep rc=$grc)"
    echo "$out"
    rc=1
fi

# self-test: the same rule run on a mutant copy of the bring-up source (a display base appended) must refuse
if [ "$rc" = 0 ]; then
    tmp=$(mktemp -d)
    trap 'rm -rf "$tmp"' EXIT
    cp "$top/win/gpu/agxkmd/core/agx_bringup.c" "$tmp/agx_bringup.c"
    printf '\n/* mutant: the disp0 base 0x488000000 must be refused */\n' >> "$tmp/agx_bringup.c"
    if ! grep -niE -e "$pat" "$tmp/agx_bringup.c" > /dev/null 2>&1; then
        echo "check_init6_display_guard: self-test mutant was accepted (no teeth)"
        rc=1
    fi
fi
[ "$rc" = 0 ] && echo "check_init6_display_guard: ok (bring-up/teardown stay clear of the display/DCP)"
exit "$rc"
