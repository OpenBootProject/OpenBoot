#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# build2.sh OUTDIR [source.cpp ...] : build vidbench (default) or the named sources of this directory for x64 + arm64 on build-vm (build.cmd takes the source name as %2), copy the exes to OUTDIR.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd); out=${1:?outdir}; shift; srcs=${*:-vidbench}; mkdir -p "$out/x64" "$out/arm64"
D=${VIDPROBE_VMDIR:-'C:\build\vidprobe'}; Df=${D//\\//}
ssh build-vm "if not exist $D mkdir $D" >/dev/null
scp -q "$here"/*.cpp "$here"/build.cmd build-vm:$Df/
for s in $srcs; do for a in x64 arm64; do ssh build-vm "$D\\build.cmd $a $s" > "$out/build-$s-$a.log" 2>&1 || { tail -30 "$out/build-$s-$a.log"; exit 1; }
  scp -q build-vm:$Df/obj_$a/$s.exe "$out/$a/"; done; done
ls -l "$out"/x64 "$out"/arm64
