#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# Host build of rtc_probe: the UMD's rtc module linked with the compiler library (same inputs as `make -C tests/agxumd_host rtc_lib`).
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd); root=$(cd "$here/../.." && pwd); U=$root/win/gpu/agxumd
AGX3C_OUT=${AGX3C_OUT:-./scratch/agx-pscbv-build/native}; MESA_BUILD=${MESA_BUILD:-./scratch/agx3c-build/mesa}; DXIL_BUILD=${DXIL_BUILD:-./scratch/agxdxil-build/build-dxil-spirv}
OUT=${OUT:-$here/build}; mkdir -p "$OUT"
MB=$MESA_BUILD/src
MESALIBS="$MB/compiler/spirv/libvtn.a $MB/compiler/nir/libnir.a $MB/compiler/libcompiler.a $MB/util/libmesa_util.a $MB/util/libmesa_util_clflush.a $MB/util/libmesa_util_clflushopt.a $MB/util/libmesa_util_simd.a $MB/util/blake3/libblake3.a $MB/c11/impl/libmesa_util_c11.a"
DXLIBS="$DXIL_BUILD/libdxil-spirv-c-static.a $DXIL_BUILD/libdxil-converter.a $DXIL_BUILD/libspirv-module.a $DXIL_BUILD/libdxil-utils.a $DXIL_BUILD/libdxil-debug.a $DXIL_BUILD/third_party/libglslang-spirv-builder.a $DXIL_BUILD/bc/libllvm-bc.a $DXIL_BUILD/third_party/libbc-decoder.a $DXIL_BUILD/third_party/libdxbc-spirv.a"
cc -std=gnu11 -O1 -g -DAGXUMD_WITH_AGX3C -I"$U" -I"$U/third_party/agx3c" -I"$U/gen" -o "$OUT/rtc_probe.o" -c "$here/rtc_probe.c"
cc -std=gnu11 -O1 -g -DAGXUMD_WITH_AGX3C -I"$U" -I"$U/third_party/agx3c" -I"$U/gen" -o "$OUT/rtc.o" -c "$U/agxumd_rtc.c"
cc -std=gnu11 -O1 -g -I"$U" -o "$OUT/dcache.o" -c "$U/agxumd_dcache.c"
g++ -o "$OUT/rtc_probe" "$OUT/rtc_probe.o" "$OUT/rtc.o" "$OUT/dcache.o" -Wl,--start-group "$AGX3C_OUT/libagx3c-dxil.a" $DXLIBS $MESALIBS "$DXIL_BUILD/third_party/SPIRV-Tools/source/libSPIRV-Tools.a" -Wl,--end-group -lz -lm -lpthread -ldl -fopenmp
echo "built $OUT/rtc_probe"
