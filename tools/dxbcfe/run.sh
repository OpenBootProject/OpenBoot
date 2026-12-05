#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# Corpus run: fxc (build-vm) -> dxilconv (build-vm, x64 System32) -> UMD rtc / agx3cc on the host.  Output table on stdout.  Needs ssh build-vm and tools/dxbcfe/build-host.sh output.
set -uo pipefail
here=$(cd "$(dirname "$0")" && pwd); root=$(cd "$here/../.." && pwd)
W=$(mktemp -d); H=${RTC_PROBE:-$here/build/rtc_probe}; A=${AGX3CC:-./scratch/agx-pscbv-build/native/agx3cc}
ssh build-vm 'mkdir C:\build\dxbcfe\src 2>nul & mkdir C:\build\dxbcfe\src\out 2>nul' || true
scp -q "$here"/shaders/*.hlsl "$here"/shaders/build*.cmd build-vm:C:/build/dxbcfe/
scp -q "$here"/dxbc2dxil_probe.c "$here"/build.cmd "$root"/win/gpu/agxumd/agxumd_dxbc.[ch] build-vm:C:/build/dxbcfe/src/
ssh build-vm 'cd /d C:\build\dxbcfe && build.cmd >nul && build-dxil.cmd >nul && cd src && build.cmd x64 >nul && for %f in (..\dxbc\*.dxbc) do dxbc2dxil_probe_x64.exe out %f' | grep rc=
scp -q "build-vm:C:/build/dxbcfe/src/out/*" "$W/"; mkdir -p "$W/dxil"; scp -q "build-vm:C:/build/dxbcfe/dxil/*" "$W/dxil/"
cd "$W"
for k in conv.cso drv.bin; do echo "### $k"; "$H" vs dwm_vs.$k quad_vs.$k | tail -n +2 || true; "$H" ps dwm_ps.$k quad_ps.$k blend_ps.$k | tail -n +2 || true
  for c in cs_copy cs_tex; do mkdir -p o; "$A" --stage cs --uav-base 1 -o o --name y $c.$k 2>&1 | grep -E "error|code_size" | sed "s/^/$c.$k: /" || true; done; done
echo "### DXC control"; "$H" vs dxil/dwm_vs.cso dxil/quad_vs.cso | tail -n +2 || true; "$H" ps dxil/dwm_ps.cso dxil/quad_ps.cso dxil/blend_ps.cso | tail -n +2 || true
