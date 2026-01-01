#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# D3D11-PATH D.27: a pixel shader compiled with -denorm ftz whose NIR carries fcanonicalize (data/fcanon_ps.hlsl) compiles with the native compiler (agx3cc); before D.27 agx3c refused
# "unsupported: nir op fcanonicalize" (DWM on 104).  SKIP when agx3cc is not built (AGX3CC=..., make -C tools/agx3c/native OUT=... RA_GEN=... agx3cc).
set -u
cc=${AGX3CC:-./scratch/agx-dwm6-build/native/agx3cc}
[ -x "$cc" ] || { echo "SKIP check_fcanon_compile: $cc not built"; exit 0; }
t=$(mktemp -d); trap 'rm -rf "$t"' EXIT
"$cc" --stage ps --rt-format rgba8_unorm --name fcanon_ps -o "$t" "$(dirname "$0")./scratch/fcanon_ps.cso" > "$t/log" 2>&1 || { cat "$t/log"; echo "FAIL check_fcanon_compile: compile refused"; exit 1; }
echo "PASS check_fcanon_compile"
