#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# build.sh OUTDIR : build copysizes_hoverpass.exe (x64 + arm64) on build-vm, selftest (WARP vs WARP, small target) there, copy the exes to OUTDIR/{x64,arm64}.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd); out=${1:?outdir}; mkdir -p "$out"
D='C:\build\hoverpass'; Df=${D//\\//}
ssh build-vm "if not exist $D mkdir $D" >/dev/null
scp -q "$here"/hoverpass.c "$here"/build.cmd build-vm:$Df/
for a in x64 arm64; do ssh build-vm "$D\\build.cmd $a" > "$out/build-$a.log" 2>&1 || { tail -30 "$out/build-$a.log"; exit 1; }; done
rc=0; ssh build-vm "cd /d $D & obj_x64\\copysizes_hoverpass.exe --selftest --size 1024x288 --frames 3 & exit /b %errorlevel%" > "$out/selftest.log" 2>&1 || rc=$?
mkdir -p "$out/x64" "$out/arm64"
scp -q build-vm:$Df/obj_arm64/copysizes_hoverpass.exe "$out/arm64/"; scp -q build-vm:$Df/obj_x64/copysizes_hoverpass.exe "$out/x64/"
tail -5 "$out/selftest.log"; echo "selftest rc=$rc"; exit $rc
