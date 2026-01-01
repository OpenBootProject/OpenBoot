#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# Edge / ANGLE caps probe (CAPTURE-G-COMPILER 19): every entry of shaders/edge through the compiler.
#   edge.sh [dxc|drv]   dxc: local DXC (SM6.0 DXIL, the D3D12 form); drv: fxc SM5.0 + dxilconv from build-vm (EDGE_DRV = the output dir of edge-drv.sh: <file>.<entry>.conv.cso)
# AGX3CC (default the build of this worktree), OUT (scratch dir).  One line per case: case, result, first refusal.
set -uo pipefail
here=$(cd "$(dirname "$0")" && pwd)
A=${AGX3CC:-./scratch/agx-edgec-build/native/agx3cc}; DXC=${DXC:-./scratch/agxdxil-build/dl-dxc/bin/dxc}
mode=${1:-dxc}; O=${OUT:-$(mktemp -d)}; mkdir -p "$O"
# case | file | entry | agx3cc options
cases='
clear_f1|clear_ps|ps_clear_f1|
clear_f1_nodepth|clear_ps|ps_clear_f1|--no-depth-out
clear_f4|clear_ps|ps_clear_f4|
clear_f8|clear_ps|ps_clear_f8|
clear_u1|clear_ps|ps_clear_u1|--rt-format r32_uint
clear_i1|clear_ps|ps_clear_i1|--rt-format r32_uint
clear_depth|clear_ps|ps_clear_depth|
passdepth|depth_ps|ps_passdepth|
vardepth|depth_ps|ps_vardepth|
sdf|deriv_ps|ps_sdf|
fwidth|deriv_ps|ps_fwidth|
ddcoarse|deriv_ps|ps_ddcoarse|
ddfine|deriv_ps|ps_ddfine|
aacircle|deriv_ps|ps_aacircle|
discard_if|discard_ps|ps_discard_if|
discard_cb|discard_ps|ps_discard_cb|
discard_else|discard_ps|ps_discard_else|
clip|discard_ps|ps_clip|
bias|samp_ps|ps_bias|
biascb|samp_ps|ps_biascb|
grad|samp_ps|ps_grad|
gradk|samp_ps|ps_gradk|
loadu|textype_ps|ps_loadu|--rt-format r32_uint
loadi|textype_ps|ps_loadi|--rt-format r32_uint
loadu_f|textype_ps|ps_loadu_f|
array|textype_ps|ps_array|
arraycb|textype_ps|ps_arraycb|
arrayld|textype_ps|ps_arrayld|
buffer|textype_ps|ps_buffer|
blend_r8|../quad_ps|main|--rt-format r8_unorm --blend add,src_alpha,inv_src_alpha,add,one,inv_src_alpha
blend_rg8|../quad_ps|main|--rt-format rg8_unorm --blend add,src_alpha,inv_src_alpha,add,one,inv_src_alpha
blend_rgba16f|../quad_ps|main|--rt-format rgba16_float --blend add,src_alpha,inv_src_alpha,add,one,inv_src_alpha
blend_rgba16f_pm|../quad_ps|main|--rt-format rgba16_float --blend add,one,inv_src_alpha,add,one,inv_src_alpha
'
pass=0; n=0
while IFS='|' read -r c f e opt; do
  [ -z "$c" ] && continue; n=$((n+1))
  if [ "$mode" = drv ]; then in=${EDGE_DRV:?}/$(basename "$f").$e.conv.cso     # fxc SM5.0 -> dxilconv (edge-drv.sh): what D3D11On12 hands the UMD, as a container
  else in=$O/$f.$e.cso; mkdir -p "$(dirname "$in")"; [ -f "$in" ] || "$DXC" -nologo -T ps_6_0 -E "$e" -Fo "$in" "$here/shaders/edge/$f.hlsl" >"$O/$c.dxc.txt" 2>&1 || { echo "$c	DXC-FAIL	$(head -c 200 "$O/$c.dxc.txt")"; continue; }; fi
  r=$("$A" --stage ps $opt -o "$O/$c" --name "$c" "$in" 2>&1)
  if echo "$r" | grep -q 'code_size'; then pass=$((pass+1)); echo "$c	PASS	$(echo "$r" | grep -o 'code_size[^,]*' | head -1)"
  else echo "$c	REFUSED	$(echo "$r" | grep -v '^$' | grep -i -m1 -E 'error|unsup|refus|not' | cut -c1-220)"; fi
done <<< "$cases"
echo "edge: $pass / $n compile"
