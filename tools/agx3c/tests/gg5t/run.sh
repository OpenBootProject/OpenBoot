#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# GG5T host check of the compiler parts: usage run.sh AGX3CC   (dxc from AGXORACLE_DXC)
A=${1:?agx3cc}; DXC=${AGXORACLE_DXC:-./scratch/agxdxil-build/dl-dxc/bin/dxc}; H=$(cd "$(dirname "$0")" && pwd); T=$(mktemp -d); rc=0
chk() { n=$1; shift; out=$("$A" --stage cs --compact-slots -o "$T" --name "$n" "$T/$n.dxil" "$@" 2>&1); echo "$out" | grep -q "$EXPECT" && echo "PASS $n $*" || { echo "FAIL $n $*: $out" | head -3; rc=1; }; }
for n in t_rwtex3d_cs t_rwbuffer_cs t_imgsize_cs; do "$DXC" -T cs_6_0 -E main -Od "$H/$n.hlsl" -Fo "$T/$n.dxil" >/dev/null || rc=1; done
EXPECT="error: unsupported"; chk t_rwtex3d_cs --gg 0xd3d; chk t_rwbuffer_cs --gg 0xd3d        # bit clear: refused as in 184
EXPECT="code_size"; chk t_rwtex3d_cs --gg 0x4000d3d
EXPECT="code_size"; chk t_rwbuffer_cs --gg 0x4000d3d --typed-fmt 16=41 --typed-fmt 17=3 --typed-fmt 0=42
EXPECT="binding cls 9"; chk t_imgsize_cs --gg 0x4000d3d
EXPECT="pack / unpack not modelled"; chk t_rwbuffer_cs --gg 0x4000d3d --typed-fmt 16=28
rm -rf "$T"; exit $rc
