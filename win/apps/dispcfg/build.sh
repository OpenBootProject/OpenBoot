#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# build.sh OUTDIR : build dispcfg (arm64 + x64) on the build VM (ssh host DISPCFG_VM, default build-vm) and copy the exes to OUTDIR with SHA256SUMS. Nothing is run or installed.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd); out=${1:?outdir}; mkdir -p "$out/x64" "$out/arm64"
host=${DISPCFG_VM:-build-vm}
D=${DISPCFG_VMDIR:-'C:\build\dispcfg'}; Df=${D//\\//}
ssh "$host" "if not exist $D mkdir $D" >/dev/null
scp -q "$here"/dispcfg.c "$here"/build.cmd "$host:$Df/"
for a in x64 arm64; do ssh "$host" "$D\\build.cmd $a" > "$out/build-$a.log" 2>&1 || { tail -30 "$out/build-$a.log"; exit 1; }; done
scp -q "$host:$Df/obj_arm64/dispcfg.exe" "$host:$Df/obj_arm64/dispcfg.pdb" "$out/arm64/"; scp -q "$host:$Df/obj_x64/dispcfg.exe" "$out/x64/"
(cd "$out" && sha256sum arm64/dispcfg.exe x64/dispcfg.exe > SHA256SUMS)
cat "$out/build-arm64.log" "$out/build-x64.log" | grep -E 'build ok|warning|error' || true
