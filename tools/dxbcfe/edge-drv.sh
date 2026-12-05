#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# fxc SM5.0 (build-vm, EWDK) + dxilconv in-driver form (dxbc2dxil_probe) of every entry of shaders/edge -> $1/<file>.<entry>.{conv.cso,drv.bin} (CAPTURE-G-COMPILER 19)
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd); root=$(cd "$here/../.." && pwd); out=${1:?outdir}; mkdir -p "$out"
W='C:\build\dxbcfe-edge'
ssh build-vm "if exist $W rmdir /s /q $W & mkdir $W\\src & mkdir $W\\dxbc & mkdir $W\\out" >/dev/null
scp -q "$here"/shaders/edge/*.hlsl "$here"/shaders/quad_ps.hlsl build-vm:C:/build/dxbcfe-edge/
scp -q "$here"/dxbc2dxil_probe.c "$here"/build.cmd "$root"/win/gpu/agxumd/agxumd_dxbc.[ch] build-vm:C:/build/dxbcfe-edge/src/
f="$out/edge-fxc.cmd"
{ echo '@echo off'; echo 'set FXC="E:\Program Files\Windows Kits\10\bin\10.0.28000.0\x64\fxc.exe"'
  for h in "$here"/shaders/edge/*.hlsl; do b=$(basename "$h" .hlsl)
    for e in $(grep -o -E ' (ps_[a-z0-9_]+)\(' "$h" | sed -E 's/ (ps_[a-z0-9_]+)\(/\1/' | sort -u); do echo "%FXC% /nologo /T ps_5_0 /E $e /Fo dxbc\\$b.$e.dxbc $b.hlsl"; done; done
  echo '%FXC% /nologo /T ps_5_0 /E main /Fo dxbc\quad_ps.main.dxbc quad_ps.hlsl'; } | sed 's/$/\r/' > "$f"
scp -q "$f" build-vm:C:/build/dxbcfe-edge/fxc.cmd
ssh build-vm "cd /d $W && fxc.cmd > fxc.log 2>&1 & type fxc.log & cd src && build.cmd x64 >nul && for %f in (..\\dxbc\\*.dxbc) do dxbc2dxil_probe_x64.exe ..\\out %f" | grep -v -E '^$' | grep -i -E 'error|rc=' | head -60
scp -q "build-vm:C:/build/dxbcfe-edge/out/*" "$out/"
ls "$out" | wc -l
