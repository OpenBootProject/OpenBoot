#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# scenes.sh OUTDIR : build d3d11scenes (x64 + arm64) on the build host (AGX_BUILD_HOST), make the WARP references (x64), run WARP against them, copy exe + ref to OUTDIR.
set -euo pipefail
. "$(cd "$(dirname "$0")" && pwd)/../../../tools/agxpkg/buildhost.sh"; agx_begin
here=$(cd "$(dirname "$0")" && pwd); out=${1:?outdir}; mkdir -p "$out"
D=${D11_VMDIR:-"$AGX_BROOT\\d3d11scenes"}; Df=${D//\\//}
agx_ssh "if not exist $D mkdir $D & if not exist $D\\ref mkdir $D\\ref" >/dev/null
scp -q "$here"/d3d11scenes.cpp "$here"/dxbc_shaders.h "$here"/build.cmd $AGX_HOST:$Df/
for a in x64 arm64; do agx_ssh "$D\\build.cmd $a" > "$out/build-$a.log" 2>&1 || { tail -30 "$out/build-$a.log"; exit 1; }; done
agx_ssh "cd /d $D & obj_x64\\d3d11scenes.exe --adapter warp --dump $D\\ref" > "$out/warp-dump.log" 2>&1 || true
agx_ssh "cd /d $D & obj_x64\\d3d11scenes.exe --adapter warp --ref $D\\ref --outdir $D" > "$out/warp-check.log" 2>&1 || true
mkdir -p "$out/ref" "$out/x64" "$out/arm64"
scp -q -r $AGX_HOST:$Df/ref/* "$out/ref/"
scp -q $AGX_HOST:$Df/obj_arm64/d3d11scenes.exe "$out/arm64/"; scp -q $AGX_HOST:$Df/obj_x64/d3d11scenes.exe "$out/x64/"
cat "$out/warp-dump.log" "$out/warp-check.log"
