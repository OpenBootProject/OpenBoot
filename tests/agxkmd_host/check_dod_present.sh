#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# Static guard for AgxDodPresentDisplayOnly (T12-fix1): the source surface is only read through a locked system mapping, and
# MoveRects are blits from the source, not in-place moves. Runs on the function body only. Fails on the pre-fix code.
set -euo pipefail
f=${1:-$(cd "$(dirname "$0")/../.." && pwd)/win/gpu/agxkmd/dod/agx_dod.c}
body=$(awk '/^static NTSTATUS AgxDodPresentDisplayOnly\(/{on=1} on{print} on&&/^}/{exit}' "$f")
[ -n "$body" ] || { echo "check_dod_present: function not found"; exit 1; }
bad=0
need() { grep -Eq "$1" <<<"$body" || { echo "check_dod_present: missing: $2"; bad=1; }; }
need 'IoAllocateMdl\(' IoAllocateMdl
need 'MM_USER_PROBE_ADDRESS' 'user/kernel probe mode choice'
need 'MmProbeAndLockPages\(mdl, *mode, *IoReadAccess\)' MmProbeAndLockPages
need '__try' __try
need '__except' __except
need 'MmGetSystemAddressForMdlSafe\(.*MdlMappingNoExecute' 'no-execute system mapping'
need 'MmUnlockPages' MmUnlockPages
need 'IoFreeMdl' IoFreeMdl
if grep -Eq 'agx_fb_move|ExAllocatePool|0x10000' <<<"$body"; then echo "check_dod_present: in-place move or pool allocation still present"; bad=1; fi
# pSource may appear only in the null check, the MDL allocation and the probe-mode choice
extra=$(grep -n 'pSource' <<<"$body" | grep -Ev '!p->pSource|IoAllocateMdl|MM_USER_PROBE_ADDRESS' || true)
[ -z "$extra" ] || { echo "check_dod_present: direct pSource use: $extra"; bad=1; }
[ $(grep -c 'IoFreeMdl' <<<"$body") -ge 3 ] || { echo "check_dod_present: IoFreeMdl not on every exit path"; bad=1; }
[ $bad = 0 ] && echo "check_dod_present: ok"
exit $bad
