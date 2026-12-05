#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# Build, package and test-sign win/usb/obusbc for ARM64 on the Windows build VM (ssh build-vm, EWDK in C:\tools\ewdk-env.cmd).
# Copies the sources to C:\build\obusbc, runs vmbuild.cmd there and fetches obj\ to win/usb/obusbc/out/ (gitignored) with SHA256SUMS.
# The test certificate (obusbc-test.pfx) stays on the VM so the thumbprint is stable between builds.
set -euo pipefail
here=$(cd "$(dirname "$0")/../.." && pwd)
src=$here/win/usb/obusbc
out=$src/out
host=${OBUSBC_VM:-build-vm}
dst='C:/build/obusbc'

ssh "$host" 'if not exist C:\build\obusbc mkdir C:\build\obusbc & if exist C:\build\obusbc\obj rmdir /s /q C:\build\obusbc\obj'
scp -rq "$src/build.cmd" "$src/vmbuild.cmd" "$src/mktestcert.ps1" "$src/sign.ps1" "$src/obusbc.inf" "$src/core" "$src/kmdf" "$host:$dst/"
mkdir -p "$out"
ssh "$host" 'C:\build\obusbc\vmbuild.cmd' | tee "$out/vmbuild.log" | grep -E '^obusbc:|^---- |INF is|ERROR|Number of errors|SignTool Error|error C|fatal error|LNK[0-9]'
rm -f "$out"/obusbc.sys "$out"/obusbc.inf "$out"/obusbc.cat "$out"/obusbc-test.cer
for f in obusbc.sys obusbc.inf obusbc.cat obusbc-test.cer; do scp -q "$host:$dst/obj/$f" "$out/$f"; done
(cd "$out" && sha256sum obusbc.sys obusbc.inf obusbc.cat obusbc-test.cer | tee SHA256SUMS)
