#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# Build win/input/obhid on Linux: clang compiles, lld-link links obhid.sys against the NuGet WDK libs, osslsigncode signs it
# with a self-made code-signing certificate (testsigning). Usage: build-obhid.sh debug|release <outdir>.
# Output: obhid.sys (signed), obhid.map, obhid.inf, obhid-test.cer; obhid.cat only when a catalog route exists.
# debug defines OBHID_TEST_INPUT. OBHID_TOOLS=<dir> is the dpkg -x root that holds osslsigncode (usr/bin).
set -euo pipefail

mode=${1:?usage: build-obhid.sh debug|release <outdir>}
out=${2:?usage: build-obhid.sh debug|release <outdir>}
top=$(cd "$(dirname "$0")/../.." && pwd)
sign_dir=${OBHID_SIGN_DIR:-$HOME/.cache/openboot-obhid-sign}
case $mode in
    debug) define=-DOBHID_TEST_INPUT ;;
    release) define= ;;
    *) echo "build-obhid: mode is debug or release" >&2; exit 1 ;;
esac

if [ -n "${OBHID_TOOLS:-}" ]; then
    PATH=$OBHID_TOOLS/usr/bin:$PATH
    LD_LIBRARY_PATH=$(echo "$OBHID_TOOLS"/usr/lib/*-linux-gnu | tr ' ' ':')${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}
    export LD_LIBRARY_PATH
fi
for t in clang lld-link openssl osslsigncode; do
    command -v "$t" >/dev/null || { echo "build-obhid: tool $t missing (OBHID_TOOLS for osslsigncode)" >&2; exit 1; }
done

eval "$(bash "$top/tools/win/fetch-wdk.sh" --check)"
wdk_root=${WDK_KM%/Include/*}
km_lib=$wdk_root/Lib/$(basename "$(dirname "$WDK_KM")")/km/ARM64
# fetch-wdk.sh keeps only the KMDF libs of the package; the kernel import libs come from the same cached package.
if [ ! -f "$km_lib/ntoskrnl.lib" ]; then
    mkdir -p "$km_lib"
    unzip -q -j "${wdk_root%/c}.nupkg" 'c/Lib/*/km/ARM64/ntoskrnl.lib' 'c/Lib/*/km/ARM64/hal.lib' \
        'c/Lib/*/km/ARM64/bufferoverflowfastfailk.lib' -d "$km_lib"
fi

mkdir -p "$out"
obj=$(mktemp -d)
trap 'rm -rf "$obj"' EXIT
cd "$top/win/input/obhid"

objs=()
for src in kmdf/*.c core/*.c; do
    o=$obj/$(basename "${src%.c}").obj
    clang --target=aarch64-pc-windows-msvc -c -O2 -g0 -fms-extensions -fms-compatibility -ffreestanding -fno-stack-protector \
        -Wall -Werror -D_ARM64_ -D_KERNEL_MODE -DKMDF_VERSION_MAJOR=1 -DKMDF_VERSION_MINOR=15 $define \
        -isystem "$WDK_KM" -isystem "$WDK_KM_CRT" -isystem "$WDK_SHARED" -isystem "$SDK_SHARED" -isystem "$WDK_KMDF" -isystem "$WDK_CASEFIX" \
        -Icore -Ikmdf -I"$top/shared/obhid" "$src" -o "$o"
    objs+=("$o")
done

lld-link /machine:arm64 /driver /subsystem:native /entry:FxDriverEntry /nodefaultlib /out:"$out/obhid.sys" /map:"$out/obhid.map" \
    /libpath:"$km_lib" /libpath:"$WDK_KMDF_LIB" "${objs[@]}" \
    ntoskrnl.lib hal.lib wdfldr.lib wdfdriverentry.lib bufferoverflowfastfailk.lib

# Test-signing certificate: made once, kept outside the repository.
# -not_before needs OpenSSL 3.4 or newer; an old or non-backdated certificate is replaced, never kept silently.
if [ ! -f "$sign_dir/obhid-test.key" ] || [ ! -f "$sign_dir/obhid-test.pem" ] ||
    ! openssl x509 -in "$sign_dir/obhid-test.pem" -noout -checkend 0 >/dev/null ||
    [ "$(openssl x509 -in "$sign_dir/obhid-test.pem" -noout -startdate | cut -d= -f2 | xargs -I{} date -u -d '{}' +%Y%m%d)" -gt 20260101 ]; then
    mkdir -p "$sign_dir"
    openssl req -x509 -newkey rsa:2048 -nodes -sha256 -not_before 20260101000000Z -days 4000 -subj "/CN=obhid-test" \
        -addext "keyUsage=digitalSignature" -addext "extendedKeyUsage=codeSigning" \
        -keyout "$sign_dir/obhid-test.key" -out "$sign_dir/obhid-test.pem" ||
        { echo "$(basename "$0"): openssl req -not_before failed (needs OpenSSL 3.4 or newer, have $(openssl version))" >&2; exit 1; }
fi
openssl x509 -in "$sign_dir/obhid-test.pem" -outform der -out "$out/obhid-test.cer"
mv "$out/obhid.sys" "$obj/obhid-unsigned.sys"
osslsigncode sign -h sha256 -certs "$sign_dir/obhid-test.pem" -key "$sign_dir/obhid-test.key" \
    -n obhid -in "$obj/obhid-unsigned.sys" -out "$out/obhid.sys" >/dev/null
cp obhid.inf "$out/obhid.inf"

echo "build-obhid: no catalog route on Linux (U5)"
exit 2
