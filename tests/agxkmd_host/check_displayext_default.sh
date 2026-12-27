#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# TB5 default plan step 7: DisplayExt defaults to 1 (the external displays of the full display path). It is safe as a default because agx_wext_start refuses
# unless DisplayMode is 3, the flip service is live and PROBE(0) has CAP_DISPLAYS; with no dock the four children stay disconnected (test_xdisp). Checks on the
# sources: the compiled-in default (agx_wddm_aux.c) and every INF of the package set carry DisplayExt = 1, with the NOCLOBBER DWORD flag as the other Parameters
# lines (an existing value of a machine stays), and DisplayMode stays 0 in the INFs (DisplayMode is the GPU stream's own decision, not this change's).
# CHECK_DEXT_DIR overrides the agxkmd directory.
set -u
here=$(cd "$(dirname "$0")" && pwd)
dir="${CHECK_DEXT_DIR:-$here/../../win/gpu/agxkmd}"
fail=0
bad() { echo "check_displayext_default: FAIL: $*"; fail=1; }
grep -Eq 'p->display_ext = 1;' "$dir/wddm/agx_wddm_aux.c" || bad "agx_wddm_aux.c: p->display_ext default is not 1"
grep -Eq 'p->display_ext_copy = 0;' "$dir/wddm/agx_wddm_aux.c" || bad "agx_wddm_aux.c: DisplayExtCopy default is not 0"
grep -Eq 'p->display_ext_hz_max = 60;' "$dir/wddm/agx_wddm_aux.c" || bad "agx_wddm_aux.c: DisplayExtHzMax default is not 60"
n=0
for f in "$dir"/agxkmd.inf "$dir"/agxkmd-umd.inf "$dir"/agxkmd-umd-4slot.inf "$dir"/agxkmd-umd-11on12.inf "$dir"/agxkmd-umd-d3d11.inf; do
    n=$((n+1))
    [ -r "$f" ] || { bad "cannot read $f"; continue; }
    grep -Eq '^HKR,Parameters,DisplayExt,0x00010003,1([[:space:]]|;|$)' "$f" || bad "$(basename "$f"): no 'HKR,Parameters,DisplayExt,0x00010003,1'"
    grep -Eq '^HKR,Parameters,DisplayMode,0x00010003,0([[:space:]]|;|$)' "$f" || bad "$(basename "$f"): DisplayMode is not left at 0"
    if grep -Eq '^HKR,Parameters,DisplayExtCopy' "$f"; then bad "$(basename "$f"): DisplayExtCopy is not a default (the copy route is a stop-gap)"; fi
done
if [ $fail -eq 0 ]; then echo "check_displayext_default: PASS ($n INFs, compiled-in default)"; fi
exit $fail
