#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# The pixel shader win/apps/d3d12tri/scenes/cb_ps.hlsl (cbuffer b0, col * tint) compiles with the native compiler (agx3cc): nbuf = 3 (CBV b0 = buffer slot 2 = U4/8), one lddev whose base is U4/8.
# SKIP when agx3cc is not built (AGX3CC=./scratch/agx-pscbv-build/native/agx3cc, make -C tools/agx3c/native OUT=... RA_GEN=... agx3cc).
set -u
cc=${AGX3CC:-./scratch/agx-pscbv-build/native/agx3cc}
dis=${AGX3DIS:-./scratch/agx-tex-fix-build/dis/build-port/agx3dis}
[ -x "$cc" ] || { echo "SKIP check_ps_cbv_compile: $cc not built"; exit 0; }
t=$(mktemp -d); trap 'rm -rf "$t"' EXIT
"$cc" --stage ps --rt-format rgba8_unorm --name cb_ps -o "$t" "$(dirname "$0")./scratch/cb_ps.cso" > "$t/log" 2>&1 || { cat "$t/log"; echo "FAIL check_ps_cbv_compile: compile refused"; exit 1; }
grep -q '^nbuf 3$' "$t/log" || { cat "$t/log"; echo "FAIL check_ps_cbv_compile: nbuf != 3"; exit 1; }
if [ -x "$dis" ]; then
  # op13582 (vec4 lddev) with the uniform object of U4/8: the object's second field is 0x08 (= 2 * 4)
  "$dis" -b "$t/cb_ps.code.bin" | awk -F'\t' '$3==13582' | grep -q '5:0400.*:0100000000000000000000000000000008000000' || { echo "FAIL check_ps_cbv_compile: no lddev from U4/8"; exit 1; }
fi
echo "PASS check_ps_cbv_compile"
