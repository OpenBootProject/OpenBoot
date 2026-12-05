#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# scachesec_smoke.sh: builds scachesec_smoke.c (SCACHESEC.md) on the Windows build host and runs it; exit 0 = PASS.
# <BROOT>\agx-scsec and runs it there (the cache directory is under that directory too).  Exit 0 = PASS.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd); root=$(cd "$here/../../.." && pwd)
. "$root/tools/agxpkg/buildhost.sh"; agx_begin
w="$AGX_BROOT\\agx-scsec"; wf="$AGX_BROOT_F/agx-scsec"
agx_ssh "(if exist $w rmdir /s /q $w) & mkdir $w"
scp -q "$here/scachesec_smoke.c" "$here/scachesec_smoke.cmd" "$root/win/gpu/agxumd/agxumd_dcache.c" "$root/win/gpu/agxumd/agxumd_dcache.h" "$root/win/gpu/agxumd/agxumd_dcache_sec_win.h" "$AGX_HOST:$wf/"
agx_ssh "$w\\scachesec_smoke.cmd"
