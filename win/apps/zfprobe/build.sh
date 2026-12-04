#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# build.sh OUTDIR : build zfprobe (x64 + arm64) on build-vm, run a writer + reader pair on WARP there (x64) as the reference, copy the exes to OUTDIR/{x64,arm64}.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd); out=${1:?outdir}; mkdir -p "$out"
D='C:\build\zfprobe'; Df=${D//\\//}
ssh build-vm "if not exist $D mkdir $D" >/dev/null
scp -q "$here"/zfprobe.c "$here"/build.cmd build-vm:$Df/
for a in x64 arm64; do ssh build-vm "$D\\build.cmd $a" > "$out/build-$a.log" 2>&1 || { tail -30 "$out/build-$a.log"; exit 1; }; done
rc=0
ssh build-vm "cd /d $D & obj_x64\\zfprobe.exe --adapter warp --writer --mib 64 & obj_x64\\zfprobe.exe --adapter warp --reader --mib 96 & exit /b %errorlevel%" > "$out/warp-ref.log" 2>&1 || rc=$?
mkdir -p "$out/x64" "$out/arm64"
scp -q build-vm:$Df/obj_arm64/zfprobe.exe "$out/arm64/"; scp -q build-vm:$Df/obj_x64/zfprobe.exe "$out/x64/"
tail -14 "$out/warp-ref.log"; echo "warp rc=$rc"; exit $rc
