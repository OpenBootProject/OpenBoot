#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# Build gpubench_metal on macOS (command-line tools are enough; no Xcode needed).
# 1. SPIRV-Cross (Apache-2.0) is built once into build/spirvcross-bin (clang++ only, no cmake).
# 2. prebuilt/spv/*.spv (from build-shaders.cmd on Windows) -> build/msl/*.msl
# 3. gpubench_metal
# Usage: ./build-mac.sh [path-to-SPIRV-Cross-source-dir]
set -e
cd "$(dirname "$0")"
SC=${1:-$PWD/build/spirvcross-src}
mkdir -p build/msl
if [ ! -x build/spirvcross-bin ]; then
  if [ ! -d "$SC" ]; then
    mkdir -p build && curl -sL https://github.com/KhronosGroup/SPIRV-Cross/archive/refs/heads/main.tar.gz | tar xz -C build && mv build/SPIRV-Cross-main "$SC"
  fi
  (cd "$SC" && clang++ -O1 -std=c++17 main.cpp spirv_cfg.cpp spirv_cross.cpp spirv_cross_parsed_ir.cpp spirv_cross_util.cpp spirv_glsl.cpp spirv_hlsl.cpp spirv_msl.cpp spirv_parser.cpp spirv_reflect.cpp spirv_cpp.cpp -o "$OLDPWD/build/spirvcross-bin")
fi
while read stage entry; do
  build/spirvcross-bin --msl --msl-version 20300 --msl-decoration-binding --entry "$entry" --output "build/msl/$entry.msl" "prebuilt/spv/$entry.spv"
done < shaders/entries.txt
clang++ -std=c++17 -O2 -fobjc-arc -x objective-c++ src/metalbench.mm -framework Metal -framework Foundation -o build/gpubench_metal
echo "built build/gpubench_metal (shaders in build/msl)"
