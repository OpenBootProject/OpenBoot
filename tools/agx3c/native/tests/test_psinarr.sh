#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# PSINARR host test (LINKAGE2 / FRAGW -12-01): bit clear = the old refusal / the row-less shape, bit set = the array lowered.  AGX3CC=<agx3cc> [PSINARR=<mask>] bash test_psinarr.sh
# Inputs (dxilconv on build-vm, vkd3d shader-interstage-interface.shader_test :221 `mov o0, v[r0.x + 1]` + `dcl_indexrange v1.xyzw 3`):
#   sif221_container.drv.bin  = the DXIL of IDxbcConverter::Convert on the container agx_dxbc_wrap_ps_arrays builds: ONE element !{i32 1, "_in1", ..., rows 3, start row 1}
#   sif221_indriver.drv.bin   = the DXIL of ConvertInDriver for the same tokens: three one-row elements _in0 .. _in2 (what the UMD gave agx3c before; a dynamic row on a one-row element)
set -u
A=${AGX3CC:?}; H=$(cd "$(dirname "$0")" && pwd); M=${PSINARR:-$(python3 -c "import re,sys; print(1 << int(re.search(r'AGX3C_GG_PSINARR\s+\(1ull << (\d+)\)', open(sys.argv[1]).read()).group(1)))" "$H/../agx3c.h")}; D=$H/data/psinarr; T=$(mktemp -d); fail=0
chk() { if [ "$2" = "$3" ]; then echo "PASS $1"; else echo "FAIL $1: got '$2' want '$3'"; fail=1; fi; }
run() { local n=$1 gg=$2; mkdir -p $T/$n.$gg; AGX3C_NIR_DUMP=1 $A --stage ps --rt-format rgba32_float --io-by-semantic --gg $gg --listing -o $T/$n.$gg $D/$n.drv.bin > $T/$n.$gg/log 2>&1; echo $?; }
rc=$(run sif221_container 0);   chk "container, bit clear: refused" "$rc" 1
chk "container, bit clear: the offset refusal named" "$(grep -c 'non-zero or dynamic offset' $T/sif221_container.0/log)" 1
rc=$(run sif221_container $M);  chk "container, bit set: compiles" "$rc" 0
for k in 1 2 3; do chk "container, bit set: row VAR$k loaded" "$(grep -c "load_interpolated_input.*location=VARYING_SLOT_VAR$k slots=1" $T/sif221_container.$M/log | awk '{print ($1>0)}')" 1; done
chk "container, bit set: select chain" "$([ "$(grep -c 'b32csel' $T/sif221_container.$M/log)" -ge 8 ] && echo 1 || echo 0)" 1
chk "container, bit set: no array load left" "$(grep -c 'load_interpolated_input.*slots=3' $T/sif221_container.$M/log | awk '{print ($1>0)}' | grep -c '^0')" 1
rc=$(run sif221_indriver 0);    chk "in-driver form: compiles (reads row 0 only: the old wrong picture)" "$rc" 0
rm -rf $T; exit $fail
