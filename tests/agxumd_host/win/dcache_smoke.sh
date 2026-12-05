#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# dcache_smoke.sh: builds tests/agxumd_host/win/dcache_smoke.c with agxumd_dcache.c (cl /W4 /WX, x64) on the Windows build host (AGX_BUILD_HOST, tools/agxpkg/BUILDHOST.md) in its own directory
# <BROOT>\agx-dcsmoke and runs it there (the cache directory is under that directory too).  Exit 0 = PASS.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd); root=$(cd "$here/../../.." && pwd)
. "$root/tools/agxpkg/buildhost.sh"; agx_begin
w="$AGX_BROOT\\agx-dcsmoke"; wf="$AGX_BROOT_F/agx-dcsmoke"
agx_ssh "(if exist $w rmdir /s /q $w) & mkdir $w"
scp -q "$here/dcache_smoke.c" "$here/dcache_smoke.cmd" "$root/win/gpu/agxumd/agxumd_dcache.c" "$root/win/gpu/agxumd/agxumd_dcache.h" "$AGX_HOST:$wf/"
agx_ssh "$w\\dcache_smoke.cmd"
