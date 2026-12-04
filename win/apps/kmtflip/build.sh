#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# build.sh OUTDIR : build kmtflip (arm64 + x64) on build-vm, run `--list` with the x64 build there (enumeration only: no agxkmd adapter on build-vm), copy the exes to OUTDIR.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd); out=${1:?outdir}; mkdir -p "$out/x64" "$out/arm64"
D=${KMTFLIP_VMDIR:-'C:\build\kmtflip'}; Df=${D//\\//}
ssh build-vm "if not exist $D mkdir $D" >/dev/null
scp -q "$here"/kmtflip.c "$here"/build.cmd "$here"/../../agxumd/agx_submit_abi.h "$here"/../../agxumd/agx_user_block.h build-vm:$Df/
for a in x64 arm64; do ssh build-vm "$D\\build.cmd $a" > "$out/build-$a.log" 2>&1 || { tail -30 "$out/build-$a.log"; exit 1; }; done
ssh build-vm "$D\\obj_x64\\kmtflip.exe --list" > "$out/list-build-vm.log" 2>&1 || true
scp -q build-vm:$Df/obj_arm64/kmtflip.exe build-vm:$Df/obj_arm64/kmtflip.pdb "$out/arm64/"; scp -q build-vm:$Df/obj_x64/kmtflip.exe "$out/x64/"
(cd "$out" && sha256sum arm64/kmtflip.exe x64/kmtflip.exe > SHA256SUMS)
cat "$out/list-build-vm.log"
