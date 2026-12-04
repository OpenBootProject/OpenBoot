#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# scenes.sh OUTDIR : build d3d12scenes (x64 + arm64) on the build host (AGX_BUILD_HOST), make the WARP reference pictures (x64 on the build host), copy exe + ref to OUTDIR.
set -euo pipefail
. "$(cd "$(dirname "$0")" && pwd)/../../../tools/agxpkg/buildhost.sh"; agx_begin
here=$(cd "$(dirname "$0")" && pwd); out=${1:?outdir}; mkdir -p "$out"
D=${SCENES_VMDIR:-${SCENES_VMDIR2:-"$AGX_BROOT\\d3d12scenes"}}; Df=${D//\\//}      # SCENES_VMDIR (or SCENES_VMDIR2): a private tree
agx_ssh "if not exist $D mkdir $D & if not exist $D\\ref mkdir $D\\ref" >/dev/null
scp -q "$here"/d3d12scenes.cpp "$here"/scenes_def.h "$here"/scene_shaders.h "$here"/build-scenes.cmd $AGX_HOST:$Df/
[ -f "$here"/agxbuild.h ] && scp -q "$here"/agxbuild.h $AGX_HOST:$Df/   # the build stamp (tools/agxpkg/stamp.sh)
for a in x64 arm64; do agx_ssh "$D\\build-scenes.cmd $a" > "$out/build-$a.log" 2>&1 || { tail -30 "$out/build-$a.log"; exit 1; }; done
agx_ssh "cd /d $D & obj_s_x64\\d3d12scenes.exe --warp --dump $D\\ref --log $D\\warp.log" > "$out/warp.log" 2>&1 || true
mkdir -p "$out/ref" "$out/x64" "$out/arm64"
scp -q -r $AGX_HOST:$Df/ref/* "$out/ref/"
scp -q $AGX_HOST:$Df/obj_s_arm64/d3d12scenes.exe "$out/arm64/"; scp -q $AGX_HOST:$Df/obj_s_x64/d3d12scenes.exe "$out/x64/"
tail -20 "$out/warp.log"
