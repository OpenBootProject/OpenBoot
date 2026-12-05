#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# Fetch the NuGet WDK ARM64 and SDK packages of the 10.0.26100 line (the WinPE the GPU S1 runs boot: dxgkrnl
# 10.0.26100.9444) for the agxkmd-init H2-INIT build: the init KMD must be compiled against the matching 26100
# headers and linked against the 26100 displib, because the 26100 DDI maximum WDDM3_2 is 0x11007 while the
# 28000 WDK's WDDM3_2 is 0x11008, and the 28000 displib's DxgkInitialize client check rejects 0x11007
# (proven by disassembly). Only curl and
# unzip run; nothing downloaded is executed. Prints the include roots and the km/ARM64 lib dir.
# --check prints the same lines from the cache, or fails when the cache is absent.
set -euo pipefail

WDK_VERSION=10.0.26100.1591
WDK_SHA256=9b018251733a6a8bf879a795fff30bbb5bc03ac28f11f56e2b827797116144e3
SDK_VERSION=10.0.26100.1591
SDK_SHA256=dd94b09e98fc808273e303d67785d8a3025956955102c39a68dcef0a7bb60f77
INC=10.0.26100.0

here=$(cd "$(dirname "$0")/../.." && pwd)
root=${AGX_WDK26100_ROOT:-$here/win/gpu/agxkmd/out/wdk26100}
wdk=$root/Microsoft.Windows.WDK.ARM64.$WDK_VERSION/c
sdk=$root/Microsoft.Windows.SDK.CPP.$SDK_VERSION/c
casefix=$root/casefix

fetch() {
    local id=$1 ver=$2 sha=$3 dir=$root/$1.$2; shift 3
    mkdir -p "$root"
    if [ ! -f "$dir.nupkg" ]; then
        curl -fsSL -o "$dir.nupkg.part" "https://www.nuget.org/api/v2/package/$id/$ver"
        mv "$dir.nupkg.part" "$dir.nupkg"
    fi
    echo "$sha  $dir.nupkg" | sha256sum -c --quiet || { echo "fetch-wdk26100: sha256 mismatch for $dir.nupkg" >&2; exit 1; }
    rm -rf "$dir"
    unzip -q "$dir.nupkg" "$@" -d "$dir"
}

if [ "${1:-}" != --check ]; then
    [ -f "$wdk/Include/$INC/km/d3dkmddi.h" ] ||
        fetch Microsoft.Windows.WDK.ARM64 $WDK_VERSION $WDK_SHA256 \
            "c/Include/$INC/km/*" "c/Include/$INC/shared/*" \
            "c/Lib/$INC/km/ARM64/displib.lib" "c/Lib/$INC/km/ARM64/ntoskrnl.lib" \
            "c/Lib/$INC/km/ARM64/hal.lib" "c/Lib/$INC/km/ARM64/libcntpr.lib" \
            "c/Lib/$INC/km/ARM64/bufferoverflowfastfailk.lib"
    [ -f "$sdk/Include/$INC/shared/d3dukmdt.h" ] ||
        fetch Microsoft.Windows.SDK.CPP $SDK_VERSION $SDK_SHA256 "c/Include/$INC/shared/*"
fi

# The headers include each other with another letter case than the file names (DriverSpecs.h is
# driverspecs.h), which a case-sensitive host cannot resolve: link each such name in $casefix.
if [ "${1:-}" != --check ]; then
    dirs=("$wdk/Include/$INC/km" "$wdk/Include/$INC/km/crt" "$wdk/Include/$INC/shared" "$sdk/Include/$INC/shared")
    rm -rf "$casefix"; mkdir -p "$casefix"
    find "${dirs[@]}" -maxdepth 1 -name '*.h' -print0 |
        xargs -0 grep -hoE '^[[:space:]]*#[[:space:]]*include[[:space:]]*[<"][^>"/]+[>"]' |
        sed -E 's/.*[<"]([^>"]+)[>"]/\1/' | sort -u | while read -r name; do
            for d in "${dirs[@]}"; do [ -e "$d/$name" ] && continue 2; done
            for d in "${dirs[@]}"; do
                real=$(find "$d" -maxdepth 1 -iname "$name" -print -quit)
                [ -n "$real" ] && { ln -sf "$real" "$casefix/$name"; break; }
            done
        done
fi

cat <<EOF
fetch-wdk26100: ok
AGX_WDK26100_KM=$wdk/Include/$INC/km
AGX_WDK26100_SHARED=$wdk/Include/$INC/shared
AGX_WDK26100_SDKSHARED=$sdk/Include/$INC/shared
AGX_WDK26100_CASEFIX=$casefix
AGX_WDK26100_LIB=$wdk/Lib/$INC/km/ARM64
EOF
