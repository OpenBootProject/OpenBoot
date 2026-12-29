#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# Syntax-only compile of the Windows glue (wddm/*.c, dod/*.c when present) against the real WDK/SDK headers with clang,
# -Wall -Wextra -Werror. This is the Linux-side twin of the cl /W4 /WX build on build-vm (tools/win/build-agxkmd.sh).
# WDK / SDK point at the NuGet Microsoft.Windows.WDK.ARM64 and Microsoft.Windows.SDK.CPP include trees (10.0.28000.0).
# AGX_WDK_CASEFIX: optional extra include dir of case-fixing links (tools/win/fetch-wdk26100.sh makes one) for a case-sensitive host.
# Missing headers are not a failure: prints "wdk-syntax: skipped (no headers)" and exits 0.
set -euo pipefail
here=$(cd "$(dirname "$0")/../.." && pwd)
a=$here/win/gpu/agxkmd
root=${AGX_WDK_ROOT:-/tmp/scratch/agxkmd-wdk/x}
WDK=${WDK:-$root/Microsoft.Windows.WDK.ARM64/c/Include/10.0.28000.0}
SDK=${SDK:-$root/Microsoft.Windows.SDK.CPP/c/Include/10.0.28000.0}

if [ ! -d "$WDK/km" ] || [ ! -d "$SDK/shared" ]; then
  echo "wdk-syntax: skipped (no headers)"
  exit 0
fi

files=("$a"/wddm/*.c)
if compgen -G "$a/dod/*.c" >/dev/null; then files+=("$a"/dod/*.c); fi
if compgen -G "$a/sys/*.c" >/dev/null; then files+=("$a"/sys/*.c); fi
inc=(-I"$a/core" -I"$here/shared/agx" -I"$a/wddm" -I"$a/sys" -I"$a/avd")
[ -d "$a/dod" ] && inc+=(-I"$a/dod")

clang --target=aarch64-pc-windows-msvc -fms-extensions -fms-compatibility -fsyntax-only \
  -D_ARM64_ -D_KERNEL_MODE -DDXGKDDI_INTERFACE_VERSION=DXGKDDI_INTERFACE_VERSION_WDDM3_0 \
  ${AGX_WDK_CASEFIX:+-isystem "$AGX_WDK_CASEFIX"} -isystem "$WDK/km" -isystem "$WDK/km/crt" -isystem "$WDK/shared" -isystem "$SDK/shared" \
  "${inc[@]}" -Wall -Wextra -Werror "${files[@]}"
echo "wdk-syntax: clean (${#files[@]} files)"
