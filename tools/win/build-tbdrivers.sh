#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# Build and package the Thunderbolt drivers win/usb/{obtb,obatc,obhpm} for ARM64 on the Windows build VM (ssh winbuild, EWDK via
# C:\tools\ewdk-env.cmd), unsigned. Copies the sources to C:\build\tb, runs tools/win/vm/tb-build.cmd per driver and fetches
# the .sys, .inf and .cat to win/usb/<driver>/out/ (gitignored) with SHA256SUMS. No signing key is used or read here.
# Usage: build-tbdrivers.sh [driver...]   (default: obtb obatc obhpm). CDEFS="/DOBTB_HW_PROBE" adds a compiler define.
set -euo pipefail
here=$(cd "$(dirname "$0")/../.." && pwd)
host=${TB_VM:-winbuild}
drivers=("$@")
[ ${#drivers[@]} -gt 0 ] || drivers=(obtb obatc obhpm)

ssh "$host" 'rmdir /s /q C:\build\tb 2>nul & mkdir C:\build\tb\win\usb C:\build\tb\openboot\src\tbcore C:\build\tb\openboot\src\soc\t6050 C:\build\tb\tools\win\vm C:\build\tb\win\input\obhid\kmdf' >/dev/null
for d in obtb obatc obhpm; do scp -rq "$here/win/usb/$d" "$host:C:/build/tb/win/usb/"; done
scp -q "$here"/openboot/src/tbcore/*.[ch] "$host:C:/build/tb/openboot/src/tbcore/"
scp -q "$here"/openboot/src/soc/t6050/tb_*.[ch] "$here"/openboot/src/soc/t6050/usb_ss_pipe.[ch] "$host:C:/build/tb/openboot/src/soc/t6050/"
scp -q "$here/win/input/obhid/kmdf/obhid_hvc_msvc.asm" "$host:C:/build/tb/win/input/obhid/kmdf/" # TB_PWR hypercall stub (tb-build.cmd :hvc)
scp -q "$here/tools/win/vm/tb-build.cmd" "$host:C:/build/tb/"
for d in "${drivers[@]}"; do
    out=$here/win/usb/$d/out
    mkdir -p "$out"
    ssh "$host" "set CDEFS=${CDEFS:-}& C:\\build\\tb\\tb-build.cmd $d" | tee "$out/build.log" | grep -E "^$d:|^---- |INF is|ERROR|error C|fatal error|LNK[0-9]|warning C" || true
    grep -q "^$d: build ok" "$out/build.log" || { echo "build-tbdrivers: $d FAILED" >&2; exit 1; }
    rm -f "$out/$d.sys" "$out/$d.inf" "$out/$d.cat"
    for f in "$d.sys" "$d.inf" "$d.cat"; do scp -q "$host:C:/build/tb/out/$d/$f" "$out/$f"; done
    (cd "$out" && sha256sum "$d.sys" "$d.inf" "$d.cat" | tee SHA256SUMS)
done
