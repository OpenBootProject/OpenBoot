#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# build_gpuonly1x1.sh OUTDIR : build copysizes_gpuonly1x1 (x64 + arm64) on build-vm, run it on WARP there (x64) as the reference, copy the exes to OUTDIR/{x64,arm64}.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd); out=${1:?outdir}; mkdir -p "$out"
D='C:\build\copysizes'; Df=${D//\\//}
ssh build-vm "if not exist $D mkdir $D" >/dev/null
scp -q "$here"/gpuonly1x1.c "$here"/build_gpuonly1x1.cmd build-vm:$Df/
for a in x64 arm64; do ssh build-vm "$D\\build_gpuonly1x1.cmd $a" > "$out/build-$a.log" 2>&1 || { tail -30 "$out/build-$a.log"; exit 1; }; done
rc=0; ssh build-vm "cd /d $D & obj_g1_x64\\copysizes_gpuonly1x1.exe --adapter warp & exit /b %errorlevel%" > "$out/warp-ref.log" 2>&1 || rc=$?
mkdir -p "$out/x64" "$out/arm64"
scp -q build-vm:$Df/obj_g1_arm64/copysizes_gpuonly1x1.exe "$out/arm64/"; scp -q build-vm:$Df/obj_g1_x64/copysizes_gpuonly1x1.exe "$out/x64/"
tail -5 "$out/warp-ref.log"; echo "warp rc=$rc"; exit $rc
