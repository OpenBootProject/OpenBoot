#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# Build, package and test-sign win/storage/obans for ARM64 on the Windows build VM (ssh build-vm, EWDK in C:\tools\ewdk-env.cmd), and build rdbench.exe beside it.
# Copies the sources to C:\build\obans, runs vmbuild.cmd there and fetches the result to ./scratch/obans/build-<short sha>/ (or $OBANS_OUT): obans.sys obans.inf
# obans.cat obans-test.cer obans.pdb rdbench.exe rdbench.pdb vmbuild.log SHA256SUMS. The package is the read-only build (build.cmd pins /DNVME_NO_WRITE=1).
# --write-gate <id> builds the write package instead: output ./scratch/obans/build-<sha>-WRITE-<id>/ (or an $OBANS_OUT whose name ends in -WRITE-<id>), the driver
# without NVME_NO_WRITE and with OBANS_WRITE_GATE_ID, "WRITE <id>" in obans.inf, rdbench.exe still read-only. The fetched package is checked by obans_package_mode.sh.
# --release builds the release package instead (the one published profile, build.cmd release): output ./scratch/obans/build-<sha>-RELEASE/ (or an $OBANS_OUT whose name
# ends in -RELEASE, with no WRITE in it), the driver compiled with OBANS_RELEASE and no gate id, obans.inf read-only, obans.sys holding obans-profile=release.
# vans_regs.h travels as C:\build\obans\include, the EL2 bench core and its headers as C:\build\obans\ob\src. The test certificate (obans-test.pfx) stays on the VM so the thumbprint is stable between builds. An existing output directory is refused, never overwritten.
set -euo pipefail
gate=
native=
release=
# --native (first argument, before --write-gate): the native transport (OBANS_NATIVE: the real ANS, no mediator). The INF that travels binds ACPI\OBNV0002 and
# names the device "native"; the output directory ends in -NATIVE (before a -WRITE-<id>). Everything else is the same package.
if [ "${1:-}" = "--native" ]; then native=1; shift; fi
case "${1:-}" in
    --write-gate) [ $# -eq 2 ] || { echo "usage: $0 [--write-gate <id> | --release]" >&2; exit 2; }
        gate=$2
        [[ $gate =~ ^[A-Za-z0-9]([A-Za-z0-9-]*[A-Za-z0-9])?$ ]] || { echo "build-obans: gate id must be letters, digits and '-' only" >&2; exit 2; } ;;
    --release) [ $# -eq 1 ] || { echo "usage: $0 [--write-gate <id> | --release]" >&2; exit 2; }
        release=1 ;;
    "") ;;
    *) echo "usage: $0 [--write-gate <id> | --release]" >&2; exit 2 ;;
esac
here=$(cd "$(dirname "$0")/../.." && pwd)
src=$here/win/storage/obans
sha=$(git -C "$here" rev-parse --short HEAD)
if [ -n "$gate" ]; then suffix=-WRITE-$gate; vmargs="write $gate"; elif [ -n "$release" ]; then suffix=-RELEASE; vmargs=release; else suffix=; vmargs=; fi
out=${OBANS_OUT:-./scratch/obans/build-$sha${native:+-NATIVE}$suffix}
if [ -n "$gate" ]; then [[ $out == *-WRITE-$gate ]] || { echo "build-obans: a write build goes into a directory ending in -WRITE-$gate" >&2; exit 1; }
elif [ -n "$release" ]; then [[ $out == *-RELEASE && $out != *WRITE* ]] || { echo "build-obans: a release build goes into a directory ending in -RELEASE with no WRITE in the name" >&2; exit 1; }
else [[ $out != *WRITE* ]] || { echo "build-obans: a read-only build does not go into a WRITE-named directory" >&2; exit 1; }; fi
host=${OBANS_VM:-build-vm}
dst='C:/build/obans'

[ -z "$(git -C "$here" status --porcelain --untracked-files=no -- win/storage/obans shared/obans tools/win include openboot/src)" ] || { echo "build-obans: tracked sources are modified; commit first" >&2; exit 1; }
[ ! -e "$out" ] || { echo "build-obans: $out exists" >&2; exit 1; }

stage=$(mktemp -d)
trap 'rm -rf "$stage"' EXIT
mkdir -p "$stage/ob/src/dbg" "$stage/ob/build"
: > "$stage/ob/build/dbg_cfg.h"
cp -R "$here/shared/obans" "$stage/core" # the core is shared with OpenBootAnsDxe; build.cmd finds it as core\ on the VM
cp "$here"/openboot/src/*.h "$stage/ob/src/"
cp "$here"/openboot/src/dbg/*.h "$stage/ob/src/dbg/"
cp "$here/openboot/src/nvme_bench_core.c" "$here/openboot/src/nvme_tcb.c" "$stage/ob/src/"
inf=$src/obans.inf
envset=
if [ -n "$native" ]; then
    inf=$stage/obans.inf
    sed -e 's/ACPI\\OBNV0001/ACPI\\OBNV0002/' -e 's/^DeviceName   = "OpenBoot vANS NVMe disk"/DeviceName   = "OpenBoot ANS NVMe disk (native)"/' "$src/obans.inf" > "$inf"
    grep -q 'ACPI\\OBNV0002' "$inf" && ! grep -q 'OBNV0001' "$inf" && grep -q '(native)' "$inf" || { echo "build-obans: the native INF was not produced" >&2; exit 1; }
    envset='set OBANS_NATIVE_BUILD=1&& '
fi

ssh "$host" 'if not exist C:\build\obans mkdir C:\build\obans & if exist C:\build\obans\obj rmdir /s /q C:\build\obans\obj & if exist C:\build\obans\ob rmdir /s /q C:\build\obans\ob & if exist C:\build\obans\tools rmdir /s /q C:\build\obans\tools'
scp -rq "$src/build.cmd" "$src/vmbuild.cmd" "$src/pack-native.cmd" "$src/mktestcert.ps1" "$src/sign.ps1" "$src/inf-mode.ps1" "$inf" "$stage/core" "$src/storport" "$src/tools" "$here/include" "$stage/ob" "$host:$dst/"
mkdir -p "$out"
rc=0
ssh "$host" "${envset}C:\\build\\obans\\vmbuild.cmd $vmargs" > "$out/vmbuild.log" || rc=$?
grep -E '^obans:|^---- |INF is|ERROR|Number of errors|SignTool Error|error C|fatal error|LNK[0-9]|warning' "$out/vmbuild.log" || true
[ "$rc" -eq 0 ] || { echo "build-obans: vmbuild.cmd failed rc=$rc (log: $out/vmbuild.log)" >&2; exit 1; }
for f in obans.sys obans.inf obans.cat obans-test.cer obans.pdb rdbench.exe rdbench.pdb; do
    scp -q "$host:$dst/obj/$f" "$out/$f"
done
mode=$(bash "$here/tools/obans_package_mode.sh" "$out") || { echo "build-obans: the package is not what was asked for" >&2; exit 1; }
want=ro; [ -z "$gate" ] || want="write $gate"; [ -z "$release" ] || want=release
[ "$mode" = "$want" ] || { echo "build-obans: package mode is '$mode', asked for '$want'" >&2; exit 1; }
echo "build-obans: package mode $mode"
if [ -n "$native" ]; then # the same driver under names of its own (obansn.*), for an installed Windows that also holds the mediated obans
    mkdir -p "$out/install"
    ssh "$host" 'call C:\tools\ewdk-env.cmd x86_arm64 >nul 2>&1 & C:\build\obans\pack-native.cmd' > "$out/install/pack.log" || { tail -5 "$out/install/pack.log" >&2; echo "build-obans: pack-native.cmd failed" >&2; exit 1; }
    grep -E '^obansn:' "$out/install/pack.log" || true
    for f in obansn.sys obansn.inf obansn.cat; do scp -q "$host:$dst/objn/$f" "$out/install/$f"; done
    cp "$out/obans-test.cer" "$out/install/obans-test.cer"
    cmp -s "$out/obans.sys" "$out/install/obansn.sys" && echo "build-obans: note: obansn.sys is byte-identical to obans.sys (signature included)" || true
    (cd "$out/install" && sha256sum obansn.sys obansn.inf obansn.cat obans-test.cer > SHA256SUMS)
fi
(cd "$out" && sha256sum obans.sys obans.inf obans.cat obans-test.cer obans.pdb rdbench.exe rdbench.pdb vmbuild.log | tee SHA256SUMS)
