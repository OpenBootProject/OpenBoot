#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# clc19.sh: Mesa's OpenCL C toolchain (mesa_clc + vtn_bindgen2) without a system change.
# Downloads Debian packages with `apt-get download`, unpacks them with `dpkg -x` into
# $PREFIX (default ./scratch/toolchains/clc19), builds mesa_clc / vtn_bindgen2 from the read-only
# Mesa tree against that prefix, and compiles src/poly/cl to SPIR-V + the NIR builder form.
# Idempotent: every step is skipped when its product exists. No sudo, no dpkg -i, no apt install.
set -euo pipefail
PREFIX=${PREFIX:-./scratch/toolchains/clc19}
MESA_SRC=${MESA_SRC:-./scratch/mesa}
VENV=${VENV:-./scratch/agx3c-venv}
ROOT=$PREFIX/root            # dpkg -x target
DEBS=$PREFIX/debs
BUILD=$PREFIX/mesa-build
OUT=$PREFIX/out
PKGS="llvm-19 llvm-19-dev llvm-19-tools libllvm19 libclang-19-dev libclang-cpp19 libclang-cpp19-dev
libclang1-19 libclang-common-19-dev libpolly-19-dev libclc-19 libclc-19-dev libllvmspirvlib19.1
libllvmspirvlib-19-dev"

mkdir -p "$DEBS" "$ROOT" "$OUT"
cd "$DEBS"
for p in $PKGS; do
  ls "${p}"_*.deb >/dev/null 2>&1 || apt-get download "$p"
done
if [ ! -f "$PREFIX/MANIFEST" ] || [ "$(ls *.deb | wc -l)" != "$(grep -c . "$PREFIX/MANIFEST")" ]; then
  : > "$PREFIX/MANIFEST"
  for d in *.deb; do
    printf '%s %s %s\n' "$(dpkg-deb -f "$d" Package)" "$(dpkg-deb -f "$d" Version)" "$(sha256sum "$d" | cut -d' ' -f1)" >> "$PREFIX/MANIFEST"
  done
fi
for d in *.deb; do
  st="$ROOT/.x.${d%.deb}"
  [ -f "$st" ] || { dpkg -x "$d" "$ROOT"; touch "$st"; }
done

LLVM=$ROOT/usr/lib/llvm-19
LIBS=$ROOT/usr/lib/x86_64-linux-gnu:$LLVM/lib
export LD_LIBRARY_PATH=$LIBS${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}
# pkg-config file of the translator, with its prefix moved into the unpacked tree
mkdir -p "$PREFIX/pkgconfig"
sed -e "s#^prefix=.*#prefix=$ROOT/usr#" -e "s#^libdir=.*#libdir=$ROOT/usr/lib/x86_64-linux-gnu#" "$ROOT/usr/lib/x86_64-linux-gnu/pkgconfig/LLVMSPIRVLib.pc" > "$PREFIX/pkgconfig/LLVMSPIRVLib.pc"
export PKG_CONFIG_PATH=$PREFIX/pkgconfig${PKG_CONFIG_PATH:+:$PKG_CONFIG_PATH}
cat > "$PREFIX/native.ini" <<NAT
[binaries]
llvm-config = '$LLVM/bin/llvm-config'
NAT
export PATH=$VENV/bin:$PATH PYTHONDONTWRITEBYTECODE=1
if [ ! -f "$BUILD/build.ninja" ] || ! grep -q "install-mesa-clc=true" "$BUILD/meson-logs/meson-log.txt"; then
  rm -rf "$BUILD"
  meson setup "$BUILD" "$MESA_SRC" --native-file "$PREFIX/native.ini" \
    -Dgallium-drivers= -Dvulkan-drivers= -Dplatforms= -Dopengl=false \
    -Dgles1=disabled -Dgles2=disabled -Dglx=disabled -Degl=disabled -Dgbm=disabled \
    -Dllvm=enabled -Dshared-llvm=enabled -Dmesa-clc=enabled -Dinstall-mesa-clc=true --prefix=$PREFIX/install -Dspirv-tools=enabled \
    -Dxmlconfig=disabled -Dzstd=disabled -Dtools= -Dbuildtype=release
fi
ninja -C "$BUILD" src/compiler/clc/mesa_clc src/compiler/spirv/vtn_bindgen2

# Proof: Mesa's poly CL library (prefix sums, GS / tess helpers) -> SPIR-V -> NIR builder C++.
S=$MESA_SRC
"$BUILD/src/compiler/clc/mesa_clc" -o "$OUT/libpoly.spv" \
  "$S/src/poly/cl/geometry.cl" "$S/src/poly/cl/tessellation.cl" -- \
  -I"$S/include" -I"$S/src/compiler/libcl" -I"$S/src/poly/cl" -I"$S/src" \
  -fmacro-prefix-map="$S/=" -cl-std=cl2.0 -D__OPENCL_VERSION__=200 \
  -DHAVE___BUILTIN_FFS -DHAVE___BUILTIN_CLZ -DNDEBUG
"$BUILD/src/compiler/spirv/vtn_bindgen2" "$OUT/libpoly.spv" "$OUT/libpoly.cpp" "$OUT/libpoly.h"
sha256sum "$OUT/libpoly.spv" "$OUT/libpoly.cpp" "$OUT/libpoly.h" > "$OUT/SHA256"
cat "$OUT/SHA256"
