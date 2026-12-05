#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# Build, package and test-sign win/gpu/agxkmd for ARM64 on the Windows build VM (ssh build-vm, EWDK in C:\tools\ewdk-env.cmd).
# Copies the sources to C:\build\agxkmd, runs vmbuild.cmd there and fetches obj\ to win/gpu/agxkmd/out/ (gitignored) with SHA256SUMS.
# The same run builds the display-only KMDOD agxdod (win/gpu/agxkmd/dod, plan T12) into obj\dod\ and fetches agxdod.{sys,inf,cat},
# and the H2-INIT variant agxkmd-init (win/gpu/agxkmd/build.cmd compiles the same sources with /DAGX_INIT_PROBE=1, S1-B2 owner
# init-test consent 2026-11-16) into obj\init\ and fetches agxkmd-init.{sys,inf,cat}.
# The same run builds the plain WDM host agxsys (win/gpu/agxkmd/sys, milestone M2, no dxgkrnl/displib) into obj\sys\ and fetches agxsys.{sys,inf,cat}.
# The test certificate (agxkmd-test.pfx) stays on the VM so the thumbprint is stable between builds; nothing
# is installed and no certificate store is touched. Refuses to start while cl.exe or link.exe runs on the VM (one build at a time).
# The H2-INIT3 variant (agxkmd-init, win/gpu/agxkmd/build.cmd's init block) is compiled against the matching 26100
# headers and linked against the 26100 displib (the WinPE target's DDI maximum is 26100 WDDM3_2 = 0x11007; the 28000
# WDK's 0x11008 is not the target value and the 28000 displib rejects 0x11007). tools/win/fetch-wdk26100.sh fetches
# the pinned 26100 NuGet WDK/SDK into win/gpu/agxkmd/out/wdk26100 (gitignored; AGX_WDK26100_ROOT overrides) and the tree
# is copied to C:\build\wdk26100 on the VM before vmbuild.cmd runs.
set -euo pipefail
here=$(cd "$(dirname "$0")/../.." && pwd)
src=$here/win/gpu/agxkmd
out=$src/out
host=${AGXKMD_VM:-build-vm}
dst='C:/build/agxkmd'

busy=$(ssh "$host" 'tasklist | findstr /i "cl.exe link.exe"' || true)
if [ -n "$busy" ]; then
  echo "build-agxkmd: a compiler or linker is running on $host, refusing to start:" >&2
  echo "$busy" >&2
  exit 2
fi

# cmd: everything after "&" on an IF line belongs to the IF body, so each IF is its own parenthesised group or the rmdirs
# never run when C:\build\agxkmd already exists (final-review-2 N-3). tests/agxkmd_host/check_build_script.sh guards this.
ssh "$host" '(if not exist C:\build\agxkmd mkdir C:\build\agxkmd) & (if exist C:\build\agxkmd\obj rmdir /s /q C:\build\agxkmd\obj) & (if exist C:\build\agxkmd\core rmdir /s /q C:\build\agxkmd\core) & (if exist C:\build\agxkmd\wddm rmdir /s /q C:\build\agxkmd\wddm) & (if exist C:\build\agxkmd\msvc rmdir /s /q C:\build\agxkmd\msvc) & (if exist C:\build\agxkmd\dod rmdir /s /q C:\build\agxkmd\dod) & (if exist C:\build\agxkmd\sys rmdir /s /q C:\build\agxkmd\sys)'
scp -rq "$src/build.cmd" "$src/vmbuild.cmd" "$src/mktestcert.ps1" "$src/sign.ps1" "$src/agxkmd.inf" "$src/core" "$src/wddm" "$src/msvc" "$src/dod" "$src/sys" "$host:$dst/"
# core\agx_submit_abi_unit.c includes ..\..\agxumd\agx_submit_abi.c (the ABI validator shared with the UMD): the three files go next to the build directory, C:\build\agxumd
ssh "$host" '(if not exist C:\build\agxumd mkdir C:\build\agxumd)'
scp -q "$here/win/gpu/agxumd/agx_submit_abi.c" "$here/win/gpu/agxumd/agx_submit_abi.h" "$here/win/gpu/agxumd/agx_user_block.h" "$here/win/gpu/agxumd/agx_user_seen.h" "$host:C:/build/agxumd/"
# 26100 headers + km libs for the agxkmd-init H2-INIT3 build (see the header note above). The scp of the
# extracted NuGet trees goes to C:\build\wdk26100 matching the paths in win/gpu/agxkmd/build.cmd's init block.
c=$(bash "$here/tools/win/fetch-wdk26100.sh" --check)
km=$(echo "$c" | awk -F= '/^AGX_WDK26100_KM=/{print $2}')
shared=$(echo "$c" | awk -F= '/^AGX_WDK26100_SHARED=/{print $2}')
sdkshared=$(echo "$c" | awk -F= '/^AGX_WDK26100_SDKSHARED=/{print $2}')
lib=$(echo "$c" | awk -F= '/^AGX_WDK26100_LIB=/{print $2}')
ssh "$host" '(if not exist C:\build\wdk26100\Include mkdir C:\build\wdk26100\Include) & (if exist C:\build\wdk26100\Include\10.0.26100.0 rmdir /s /q C:\build\wdk26100\Include\10.0.26100.0) & (if not exist C:\build\wdk26100\SdkInclude mkdir C:\build\wdk26100\SdkInclude) & (if exist C:\build\wdk26100\SdkInclude\10.0.26100.0 rmdir /s /q C:\build\wdk26100\SdkInclude\10.0.26100.0) & (if not exist C:\build\wdk26100\Lib mkdir C:\build\wdk26100\Lib) & (if exist C:\build\wdk26100\Lib\10.0.26100.0 rmdir /s /q C:\build\wdk26100\Lib\10.0.26100.0)'
mkdir -p /tmp/kernel-wdk26100-stage/Include /tmp/kernel-wdk26100-stage/SdkInclude /tmp/kernel-wdk26100-stage/Lib
rm -rf /tmp/kernel-wdk26100-stage/Include/10.0.26100.0 /tmp/kernel-wdk26100-stage/SdkInclude/10.0.26100.0 /tmp/kernel-wdk26100-stage/Lib/10.0.26100.0
cp -a "$km/.." /tmp/kernel-wdk26100-stage/Include/10.0.26100.0
mkdir -p /tmp/kernel-wdk26100-stage/SdkInclude/10.0.26100.0
cp -a "$sdkshared" /tmp/kernel-wdk26100-stage/SdkInclude/10.0.26100.0/
cp -a "$lib/../.." /tmp/kernel-wdk26100-stage/Lib/10.0.26100.0.partial && mv /tmp/kernel-wdk26100-stage/Lib/10.0.26100.0.partial /tmp/kernel-wdk26100-stage/Lib/10.0.26100.0
scp -rq /tmp/kernel-wdk26100-stage/Include/10.0.26100.0 "$host:C:/build/wdk26100/Include/"
scp -rq /tmp/kernel-wdk26100-stage/SdkInclude/10.0.26100.0 "$host:C:/build/wdk26100/SdkInclude/"
scp -rq /tmp/kernel-wdk26100-stage/Lib/10.0.26100.0 "$host:C:/build/wdk26100/Lib/"
rm -rf /tmp/kernel-wdk26100-stage
mkdir -p "$out"
rc=0
ssh "$host" 'C:\build\agxkmd\vmbuild.cmd' | tee "$out/vmbuild.log" | grep -E '^agxkmd:|^agxdod:|^agxsys:|^---- |INF is|ERROR|Number of errors|SignTool Error|error C|fatal error|warning C|LNK[0-9]|error LNK|DxgkInitializeDisplayOnlyDriver' || true
rm -f "$out"/agxkmd.sys "$out"/agxkmd.inf "$out"/agxkmd.cat "$out"/agxkmd-test.cer "$out"/agxdod.sys "$out"/agxdod.inf "$out"/agxdod.cat "$out"/agxkmd-init.sys "$out"/agxkmd-init.inf "$out"/agxkmd-init.cat "$out"/agxsys.sys "$out"/agxsys.inf "$out"/agxsys.cat "$out"/SHA256SUMS
for f in agxkmd.sys agxkmd.inf agxkmd.cat agxkmd-test.cer; do scp -q "$host:$dst/obj/$f" "$out/$f" || rc=1; done
for f in agxdod.sys agxdod.inf agxdod.cat; do scp -q "$host:$dst/obj/dod/$f" "$out/$f" || rc=1; done
for f in agxkmd-init.sys agxkmd-init.inf agxkmd-init.cat; do scp -q "$host:$dst/obj/init/$f" "$out/$f" || rc=1; done
for f in agxsys.sys agxsys.inf agxsys.cat; do scp -q "$host:$dst/obj/sys/$f" "$out/$f" || rc=1; done
if [ "$rc" -ne 0 ]; then echo "build-agxkmd: build failed, see $out/vmbuild.log" >&2; exit 1; fi
if ! grep -q '^agxkmd: build ok ' "$out/vmbuild.log" || ! grep -q '^---- infverif rc=0' "$out/vmbuild.log"; then
  echo "build-agxkmd: no 'build ok' line or infverif rc is not 0, see $out/vmbuild.log" >&2
  exit 1
fi
if ! grep -q '^agxdod: build ok ' "$out/vmbuild.log" || ! grep -q '^---- infverif agxdod rc=0' "$out/vmbuild.log" ||
   ! grep -qE 'DxgkInitializeDisplayOnlyDriver.*displib' "$out/vmbuild.log"; then
  echo "build-agxkmd: no 'agxdod: build ok' line, agxdod infverif rc is not 0, or the link map has no DxgkInitializeDisplayOnlyDriver from displib; see $out/vmbuild.log" >&2
  exit 1
fi
if ! grep -q '^agxkmd-init: build ok ' "$out/vmbuild.log" || ! grep -q '^---- infverif agxkmd-init rc=0' "$out/vmbuild.log"; then
  echo "build-agxkmd: no 'agxkmd-init: build ok' line or agxkmd-init infverif rc is not 0, see $out/vmbuild.log" >&2
  exit 1
fi
if ! grep -q '^agxsys: build ok ' "$out/vmbuild.log" || ! grep -q '^---- infverif agxsys rc=0' "$out/vmbuild.log"; then
  echo "build-agxkmd: no 'agxsys: build ok' line or agxsys infverif rc is not 0, see $out/vmbuild.log" >&2
  exit 1
fi
(cd "$out" && sha256sum agxkmd.sys agxkmd.inf agxkmd.cat agxkmd-test.cer agxdod.sys agxdod.inf agxdod.cat agxkmd-init.sys agxkmd-init.inf agxkmd-init.cat agxsys.sys agxsys.inf agxsys.cat | tee SHA256SUMS)
