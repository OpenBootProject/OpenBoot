#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# Fetch the NuGet WDK ARM64 package (km headers, KMDF headers and libs) and the SDK package (shared headers such as
# hidclass.h, which hidport.h includes) for the obhid syntax check and link. Only curl and unzip run; nothing
# downloaded is executed. Prints the include roots and the KMDF paths for the pinned KMDF version.
# --check downloads nothing: it prints the same lines from the cache, or fails when the cache is absent.
set -euo pipefail

WDK_VERSION=10.0.28000.2526
WDK_SHA256=dcd83a77c83ee3163fa07b26421c0b132af0ea446d391bda2e63ac6664a261a5
SDK_VERSION=10.0.28000.2957
SDK_SHA256=f0a200dae58858f418b30dc9e2f52b4188f97eb7837bd4f73074652a01937ddd
KMDF_VERSION=1.15
INC=10.0.28000.0

root=${OBHID_WDK:-$HOME/.cache/openboot-wdk}
wdk=$root/Microsoft.Windows.WDK.ARM64.$WDK_VERSION/c
sdk=$root/Microsoft.Windows.SDK.CPP.$SDK_VERSION/c
casefix=$root/casefix

# fetch <package id> <version> <sha256> <unzip pattern>...
fetch() {
    local id=$1 ver=$2 sha=$3 dir=$root/$1.$2; shift 3
    mkdir -p "$root"
    if [ ! -f "$dir.nupkg" ]; then
        curl -fsSL -o "$dir.nupkg.part" "https://www.nuget.org/api/v2/package/$id/$ver"
        mv "$dir.nupkg.part" "$dir.nupkg"
    fi
    echo "$sha  $dir.nupkg" | sha256sum -c --quiet || { echo "fetch-wdk: sha256 mismatch for $dir.nupkg" >&2; exit 1; }
    rm -rf "$dir"
    unzip -q "$dir.nupkg" "$@" -d "$dir"
}

if [ "${1:-}" != --check ]; then
    [ -f "$wdk/Include/wdf/kmdf/$KMDF_VERSION/wdf.h" ] ||
        fetch Microsoft.Windows.WDK.ARM64 $WDK_VERSION $WDK_SHA256 'c/Include/*' 'c/Lib/wdf/kmdf/ARM64/*'
    [ -f "$sdk/Include/$INC/shared/hidclass.h" ] ||
        fetch Microsoft.Windows.SDK.CPP $SDK_VERSION $SDK_SHA256 "c/Include/$INC/shared/*"
fi

# The headers include each other with other letter case than the file names (WdfQueryInterface.h is
# wdfqueryinterface.h), which a case-sensitive host cannot resolve: link each such name in $casefix.
if [ "${1:-}" != --check ]; then
    dirs=("$wdk/Include/$INC/km" "$wdk/Include/$INC/km/crt" "$wdk/Include/$INC/shared" "$sdk/Include/$INC/shared" "$wdk/Include/wdf/kmdf/$KMDF_VERSION")
    rm -rf "$casefix"; mkdir -p "$casefix"
    find "${dirs[@]}" -maxdepth 1 -name '*.h' -print0 |
        xargs -0 grep -hoE '^[[:space:]]*#[[:space:]]*include[[:space:]]*[<"][^>"/]+[>"]' |
        sed -E 's/.*[<"]([^>"]+)[>"]/\1/' | sort -u | while read -r name; do
            for d in "${dirs[@]}"; do [ -e "$d/$name" ] && continue 2; done
            for d in "${dirs[@]}"; do
                real=$(find "$d" -maxdepth 1 -iname "$name" -print -quit)
                [ -n "$real" ] && { ln -s "$real" "$casefix/$name"; break; }
            done
        done || true
fi

for f in "$wdk/Include/wdf/kmdf/$KMDF_VERSION/wdf.h" \
         "$wdk/Lib/wdf/kmdf/ARM64/$KMDF_VERSION/wdfdriverentry.lib" \
         "$wdk/Lib/wdf/kmdf/ARM64/$KMDF_VERSION/wdfldr.lib" \
         "$sdk/Include/$INC/shared/hidclass.h" \
         "$casefix"; do
    [ -e "$f" ] || { echo "fetch-wdk: $f missing (run tools/win/fetch-wdk.sh)" >&2; exit 1; }
done

echo "WDK_KM=$wdk/Include/$INC/km"
echo "WDK_KM_CRT=$wdk/Include/$INC/km/crt"
echo "WDK_SHARED=$wdk/Include/$INC/shared"
echo "SDK_SHARED=$sdk/Include/$INC/shared"
echo "WDK_KMDF=$wdk/Include/wdf/kmdf/$KMDF_VERSION"
echo "WDK_KMDF_LIB=$wdk/Lib/wdf/kmdf/ARM64/$KMDF_VERSION"
echo "WDK_CASEFIX=$casefix"
