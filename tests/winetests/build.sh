#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# build.sh [ROOT] : fetch Wine 11.0 + llvm-mingw, patch a COPY of dlls/d3d11/tests/d3d11.c, build d3d11_test.exe (Windows ARM64, or x64 with ARCH=x86_64).
# ARCH=x86_64 builds a reference copy into ROOT/build-x86_64 (default aarch64 -> ROOT/build).
# ROOT defaults to ./scratch/winetests. Wine sources stay under ROOT/src (LGPL, never in this repo, never in a driver package).
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd); ROOT=${1:-./scratch/winetests}
WINE_VER=11.0; WINE_SHA=c07a6857933c1fc60dff5448d79f39c92481c1e9db5aa628db9d0358446e0701
LLVM_TAG=20261117; LLVM_NAME=llvm-mingw-$LLVM_TAG-ucrt-ubuntu-22.04-x86_64
LLVM_SHA=e7a15a49a2ea95e9f3d8a9d0cfabe5052a4b10fb4777cc54de5a8c27b64bb701
mkdir -p "$ROOT"/{dl,src,toolchain,build,shim/wine}
fetch() { # url file sha
  [ -f "$ROOT/dl/$2" ] || curl -sfL --max-time 900 -o "$ROOT/dl/$2" "$1"
  echo "$3  $ROOT/dl/$2" | sha256sum -c --status || { echo "sha256 mismatch: $2" >&2; exit 1; }; }
fetch https://dl.winehq.org/wine/source/${WINE_VER}/wine-$WINE_VER.tar.xz wine-$WINE_VER.tar.xz $WINE_SHA
fetch https://github.com/mstorsjo/llvm-mingw/releases/download/$LLVM_TAG/$LLVM_NAME.tar.xz $LLVM_NAME.tar.xz $LLVM_SHA
[ -d "$ROOT/src/wine-$WINE_VER" ] || tar -xf "$ROOT/dl/wine-$WINE_VER.tar.xz" -C "$ROOT/src"
[ -d "$ROOT/toolchain/$LLVM_NAME" ] || tar -xf "$ROOT/dl/$LLVM_NAME.tar.xz" -C "$ROOT/toolchain"
W=$ROOT/src/wine-$WINE_VER; T=$W/dlls/d3d11/tests; TC=$ROOT/toolchain/$LLVM_NAME/bin; B=$ROOT/build; ARCH=${ARCH:-aarch64}; [ "$ARCH" = aarch64 ] || B=$ROOT/build-$ARCH; mkdir -p "$B"
# shim include dir: Wine's own test.h / debug.h (mingw windows headers are used for everything else) + a 1-enum wined3d.h
ln -sf "$W/include/wine/test.h" "$ROOT/shim/wine/test.h"; ln -sf "$W/include/wine/debug.h" "$ROOT/shim/wine/debug.h"
cp "$here/shim/wined3d.h" "$ROOT/shim/wine/wined3d.h"; cp "$here/shim/winesupport.c" "$ROOT/shim/winesupport.c"
cp "$T/d3d11.c" "$B/d3d11.c"; cp "$T/resource.rc" "$T/h264_frame0" "$T/h264_frame1" "$B/"
patch -s -p0 "$B/d3d11.c" < "$here/patches/d3d11-winetests.patch"
CC=$TC/$ARCH-w64-mingw32-clang
(cd "$B" && "$TC/$ARCH-w64-mingw32-windres" -I. resource.rc -o resource.o &&
 "$CC" -O1 -DSTANDALONE -D__WINESRC__ -DDECLSPEC_EXPORT= -include stddef.h -I"$ROOT/shim" -Wno-everything \
   d3d11.c "$ROOT/shim/winesupport.c" resource.o -o d3d11_test.exe \
   -ld3d11 -ldxgi -ld3dcompiler_47 -luser32 -lgdi32 -lntdll -lole32 -ldxguid -luuid -static)
echo "built $B/d3d11_test.exe (Wine $WINE_VER, sha256 $WINE_SHA)"; file "$B/d3d11_test.exe"
