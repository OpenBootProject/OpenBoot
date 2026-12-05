#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# Build, package and test-sign win/network/obwlan-n1 for ARM64 on the Windows build VM (ssh build-vm, EWDK in C:\tools\ewdk-env.cmd).
# Copies the sources to C:\build\obwlan, runs vmbuild.cmd there and fetches obj\ to win/network/obwlan-n1/out/ (gitignored) with SHA256SUMS.
# The test certificate (obwlan-test.pfx) stays on the VM so the thumbprint is stable between builds.
set -euo pipefail
here=$(cd "$(dirname "$0")/../.." && pwd)
src=$here/win/network/obwlan-n1
out=$src/out
host=${OBWLAN_VM:-build-vm}
dst=${OBWLAN_DST:-C:/build/obwlan-ihv} # the build directory on the VM (another one for a parallel build)

win=${dst//\//\\}
ssh "$host" "if not exist $win mkdir $win & if exist $win\\obj rmdir /s /q $win\\obj"
scp -rq "$src/build.cmd" "$src/vmbuild.cmd" "$src/mktestcert.ps1" "$src/sign.ps1" "$src/obwlan.inf" "$src/core" "$src/kmdf" "$src/ihv" "$host:$dst/"
mkdir -p "$out"
ssh "$host" "$win\\vmbuild.cmd" | tee "$out/vmbuild.log" | grep -E '^obwlan:|^---- |INF is|ERROR|Number of errors|SignTool Error|error C|fatal error|LNK[0-9]'
rm -f "$out"/obwlan.sys "$out"/obwlanihv.dll "$out"/obwlan.inf "$out"/obwlan.cat "$out"/obwlan-test.cer
for f in obwlan.sys obwlanihv.dll obwlan.inf obwlan.cat obwlan-test.cer; do scp -q "$host:$dst/obj/$f" "$out/$f"; done
(cd "$out" && sha256sum obwlan.sys obwlanihv.dll obwlan.inf obwlan.cat obwlan-test.cer | tee SHA256SUMS)
