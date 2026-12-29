#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# H2-INIT gate (S1-B2, owner init-test consent 2026-11-16): the compile-time AGX_INIT_PROBE variant is the only init-probe
# path, and it encodes exactly that consent — no more:
#  1. wddm/agx_wddm.c: every reference to agx_bringup_init_probe sits inside an #ifdef AGX_INIT_PROBE block, and that block
#     reads no registry value (no AgxArmed / AgxHwqA25Shl2Write / AgxHwqA18RtkitBufFlags read: the dedicated binary is the
#     consent, so there is no registry or launcher bypass to create). The normal binary never runs the init sequence.
#  2. shared/agx/agx_bringup.c: the normal ladder agx_bringup_run never calls agx_bringup_init_probe; the only reference is the
#     exported definition itself. A grep that cannot run (missing file) is a failure, never a pass.
# AGXKMD_ROOT overrides the win/gpu/agxkmd directory and AGXKMD_SHARED the shared/agx directory for the self-test.
set -u
root="${AGXKMD_ROOT:-$(cd "$(dirname "$0")/../../win/gpu/agxkmd" && pwd)}"
w="$root/wddm/agx_wddm.c"
c="${AGXKMD_SHARED:-$(cd "$(dirname "$0")/../../shared/agx" && pwd)}/agx_bringup.c"
rc=0
for f in "$w" "$c"; do
    if [ ! -f "$f" ]; then echo "check_init_probe_gated: FAIL (missing $f)"; exit 1; fi
done

# every #ifdef AGX_INIT_PROBE block of the glue, concatenated
blk=$(awk '/^#ifdef AGX_INIT_PROBE/{on=1} on{print} on&&/^#endif/{on=0}' "$w")
if ! grep -q "agx_bringup_init_probe" "$w"; then
    echo "check_init_probe_gated: FAIL (agx_wddm.c has no init-probe caller at all)"
    rc=1
elif ! printf '%s\n' "$blk" | grep -q "agx_bringup_init_probe"; then
    echo "check_init_probe_gated: FAIL (agx_bringup_init_probe is referenced outside every #ifdef AGX_INIT_PROBE block)"
    rc=1
fi
if [ -n "$blk" ] && printf '%s\n' "$blk" | grep -q "agx_os_wdm_read_dword"; then
    echo "check_init_probe_gated: FAIL (the AGX_INIT_PROBE block reads a registry value: a consent bypass)"
    rc=1
fi

# the normal ladder has no init writes: no reference to the init probe in the core but its definition (and its stop-name string)
if grep -n "agx_bringup_init_probe" "$c" | grep -vE ":[a-z_]* *agx_status agx_bringup_init_probe\(struct agx_bringup \*b\)$|:agx_status agx_bringup_init_probe\(struct agx_bringup \*b\)$" | grep -v '"agx_bringup_init_probe"'; then
    echo "check_init_probe_gated: FAIL (agx_bringup.c references agx_bringup_init_probe outside its definition)"
    rc=1
fi
[ "$rc" -eq 0 ] && echo "check_init_probe_gated: ok"
exit "$rc"
