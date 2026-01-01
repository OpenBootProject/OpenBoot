#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# build.sh OUTDIR : build presentsmoke (x64 + arm64) on build-vm, run all five cases on WARP there (x64, --adapter warp) as a smoke test, copy the exes to OUTDIR. KFIX.md.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd); out=${1:?outdir}; mkdir -p "$out"
D='C:\build\presentsmoke'; Df=${D//\\//}
ssh build-vm "if not exist $D mkdir $D" >/dev/null
scp -q "$here"/presentsmoke.c "$here"/build.cmd build-vm:$Df/
for a in x64 arm64; do ssh build-vm "$D\\build.cmd $a" > "$out/build-$a.log" 2>&1 || { tail -30 "$out/build-$a.log"; exit 1; }; done
ssh build-vm "cd /d $D & obj_x64\\presentsmoke.exe --adapter warp" > "$out/warp-smoke.log" 2>&1 || true
mkdir -p "$out/x64" "$out/arm64"
scp -q build-vm:$Df/obj_arm64/presentsmoke.exe "$out/arm64/"; scp -q build-vm:$Df/obj_x64/presentsmoke.exe "$out/x64/"
cat "$out/warp-smoke.log"
