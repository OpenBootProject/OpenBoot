#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# Fetch and build the host tools of the DXIL path under ./scratch/agxdxil-build (never into the repository):
#   dl-dxc/       DirectXShaderCompiler release binary (linux x86_64, `dxc`, libdxcompiler.so, libdxil.so)  [MS: NCSA-style LLVM licence + MS licence, in the archive]
#   dl-cmake/     Kitware CMake release binary (only because the host has no cmake)
#   src-dxil-spirv/, build-dxil-spirv/   dxil-spirv (MIT) with its submodules, built with the host cmake + ninja
# Usage: tools/agxdxil/fetch_build.sh [ROOT]      (default ROOT=./scratch/agxdxil-build; each download goes into its own new directory)
set -eu
ROOT=${1:-./scratch/agxdxil-build}
DXC_URL=https://github.com/microsoft/DirectXShaderCompiler/releases/download/v1.9.2609/linux_dxc_2026_09_28.x86_x64.tar.gz
CMAKE_URL=https://github.com/Kitware/CMake/releases/download/v4.5.1/cmake-4.5.1-linux-x86_64.tar.gz
DXIL_SPIRV_COMMIT=34f0ff845eb7f1ca76ca8df5d1593d6913f19e9c
mkdir -p "$ROOT"
if [ ! -x "$ROOT/dl-dxc/bin/dxc" ]; then
  mkdir "$ROOT/dl-dxc" && (cd "$ROOT/dl-dxc" && curl -sLf -O "$DXC_URL" && tar xzf "$(basename "$DXC_URL")")
fi
if ! command -v cmake >/dev/null && [ ! -x "$ROOT/dl-cmake/cmake-4.5.1-linux-x86_64/bin/cmake" ]; then
  mkdir "$ROOT/dl-cmake" && (cd "$ROOT/dl-cmake" && curl -sLf -O "$CMAKE_URL" && tar xzf "$(basename "$CMAKE_URL")")
fi
if [ ! -d "$ROOT/src-dxil-spirv" ]; then
  git clone -q https://github.com/HansKristian-Work/dxil-spirv.git "$ROOT/src-dxil-spirv"
  (cd "$ROOT/src-dxil-spirv" && git checkout -q "$DXIL_SPIRV_COMMIT" && git submodule update --init --recursive)
fi
if [ ! -x "$ROOT/build-dxil-spirv/dxil-spirv" ]; then
  export PATH="$ROOT/dl-cmake/cmake-4.5.1-linux-x86_64/bin:$PATH"
  command -v ninja >/dev/null || export PATH="./scratch/agx3c-venv/bin:$PATH"     # ninja from the agx3c venv when the host has none
  mkdir -p "$ROOT/build-dxil-spirv" && cd "$ROOT/build-dxil-spirv"
  cmake -G Ninja -DCMAKE_BUILD_TYPE=Release ../src-dxil-spirv >cmake.log 2>&1
  ninja >ninja.log 2>&1
fi
echo "dxc:        $ROOT/dl-dxc/bin/dxc  (LD_LIBRARY_PATH=$ROOT/dl-dxc/lib)"
echo "dxil-spirv: $ROOT/build-dxil-spirv/dxil-spirv"
