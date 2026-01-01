#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# build.sh OUTDIR : build dwmprobe (x64 + arm64) on build-vm, run it on WARP there (every step must pass on WARP), copy the exes to OUTDIR.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd); out=${1:?outdir}; mkdir -p "$out/x64" "$out/arm64"
D=${DWMPROBE_VMDIR:-'C:\build\dwmprobe'}; Df=${D//\\//}
ssh build-vm "if not exist $D mkdir $D" >/dev/null
scp -q "$here"/dwmprobe.cpp "$here"/build.cmd build-vm:$Df/
for a in x64 arm64; do ssh build-vm "$D\\build.cmd $a" > "$out/build-$a.log" 2>&1 || { tail -30 "$out/build-$a.log"; exit 1; }; done
ssh build-vm "$D\\obj_x64\\dwmprobe.exe --adapter warp" > "$out/warp.log" 2>&1 || true
scp -q build-vm:$Df/obj_arm64/dwmprobe.exe "$out/arm64/"; scp -q build-vm:$Df/obj_x64/dwmprobe.exe "$out/x64/"
cat "$out/warp.log"
