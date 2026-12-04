#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# build.sh OUTDIR : build vdec12 (arm64 + x64) on build-vm and copy the exes to OUTDIR (no run: it needs the AVD decoder; WARP has no H.264 decoder).
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd); out=${1:?outdir}; mkdir -p "$out/x64" "$out/arm64"
D=${VDEC12_VMDIR:-'C:\build\vdec12'}; Df=${D//\\//}
ssh build-vm "if not exist $D mkdir $D" >/dev/null
scp -q "$here"/vdec12.cpp "$here"/build.cmd build-vm:$Df/
for a in arm64 x64; do ssh build-vm "$D\\build.cmd $a" > "$out/build-$a.log" 2>&1 || { tail -30 "$out/build-$a.log"; exit 1; }; done
scp -q build-vm:$Df/obj_arm64/vdec12.exe "$out/arm64/"; scp -q build-vm:$Df/obj_x64/vdec12.exe "$out/x64/"
(cd "$out" && sha256sum arm64/vdec12.exe x64/vdec12.exe)
