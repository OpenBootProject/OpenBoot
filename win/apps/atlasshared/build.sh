#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# build.sh OUTDIR : build copysizes_ribw.exe / copysizes_ribr.exe (x64 + arm64) on build-vm, selftest (WARP vs WARP, both processes), copy to OUTDIR/{x64,arm64}.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd); out=${1:?outdir}; mkdir -p "$out"
D='C:\build\atlasshared'; Df=${D//\\//}
ssh build-vm "if not exist $D mkdir $D" >/dev/null
scp -q "$here"/atlasshared.c "$here"/build.cmd "$here"/../hoverpass/hoverpass.c build-vm:$Df/
for a in x64 arm64; do ssh build-vm "$D\\build.cmd $a" > "$out/build-$a.log" 2>&1 || { tail -30 "$out/build-$a.log"; exit 1; }; done
rc=0; ssh build-vm "cd /d $D & obj_x64\\copysizes_ribw.exe --selftest --frames 6 --verbose & exit /b %errorlevel%" > "$out/selftest.log" 2>&1 || rc=$?
mkdir -p "$out/x64" "$out/arm64"
for a in x64 arm64; do for n in ribw ribr; do scp -q build-vm:$Df/obj_$a/copysizes_$n.exe "$out/$a/"; done; done
tail -8 "$out/selftest.log"; echo "selftest rc=$rc"; exit $rc
