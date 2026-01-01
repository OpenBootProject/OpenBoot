#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# FPSEM / UAVDISC host test (bit clear = the old shape, bit set = the decoded shape).  AGX3CC=<agx3cc> bash test_fpsem.sh
# Inputs: DXIL programs of ConvertInDriver from the vkd3d cases (FPSEM-DECODE.md); expectations: oracle programs of the decode (mul0 / sel1 / sin / uavdisc / disc2).
set -u
A=${AGX3CC:?}; D=$(cd "$(dirname "$0")" && pwd)./scratch/fpsem; T=$(mktemp -d); fail=0
FPSEM=0x4; UAVD=0x40
run() { local n=$1 gg=$2; shift 2; rm -rf $T/$n.$gg; mkdir -p $T/$n.$gg; $A --stage ps --rt-format rgba32_float --io-by-semantic --gg $gg --listing -o $T/$n.$gg "$@" $D/$n.drv.bin > $T/$n.$gg/log 2>&1; echo $?; }
ninstr() { sed -n 's/^ninstr //p' $T/$1.$2/log | head -1; }
chk() { if [ "$2" = "$3" ]; then echo "PASS $1"; else echo "FAIL $1: got '$2' want '$3'"; fail=1; fi; }
# C1: 0 * x and 0 / x are kept with the bit (15 and 32 instructions, FPSEM-DECODE section 2), folded without it (10)
run a_mul0_gis 0 >/dev/null; run a_mul0_gis $FPSEM >/dev/null; chk "mul0 clear" "$(ninstr a_mul0_gis 0)" 10; chk "mul0 FPSEM" "$(ninstr a_mul0_gis $FPSEM)" 15
run c_div0b_gis 0 >/dev/null; run c_div0b_gis $FPSEM >/dev/null; chk "div0 clear" "$(ninstr c_div0b_gis 0)" 10; chk "div0 FPSEM" "$(ninstr c_div0b_gis $FPSEM)" 32
# C4: dp4 + dp3 accumulate forward and stay separate (10 -> 24 instructions)
run h_dot2_gis 0 >/dev/null; run h_dot2_gis $FPSEM >/dev/null; chk "dot clear" "$(ninstr h_dot2_gis 0)" 10; chk "dot FPSEM" "$(ninstr h_dot2_gis $FPSEM)" 24
# C2: PS flt32 select codes: 3 / 7 (true for a NaN) clear, 1 / 2 (ordered, oracle sel1) with the bit
run j_fcmp_gis 0 >/dev/null; run j_fcmp_gis $FPSEM >/dev/null
chk "fcmp clear: cc 3/7" "$(grep -c 'op10605 .*, #0x[37], ' $T/j_fcmp_gis.0/j_fcmp_gis.drv.s | awk '{print ($1>0)}')" 1
c37() { grep -c 'op10605 R[0-9]*, #0x0, #0x[37], ' $T/j_fcmp_gis.$1/j_fcmp_gis.drv.s; }
chk "fcmp FPSEM: fewer cc 3/7 selects" "$([ "$(c37 $FPSEM)" -lt "$(c37 0)" ] && echo 1 || echo 0)" 1
chk "fcmp FPSEM: cc 1 select present" "$(grep -c 'op10605 R[0-9]*, #0x0, #0x1, ' $T/j_fcmp_gis.$FPSEM/j_fcmp_gis.drv.s | awk '{print ($1>0)}')" 1
# C3: sin / cos tail (x - x for the else arm): one op1020 more per component
run e_sin1a_gis 0 >/dev/null; run e_sin1a_gis $FPSEM >/dev/null; chk "sin clear" "$(ninstr e_sin1a_gis 0)" 82; chk "sin FPSEM" "$(ninstr e_sin1a_gis $FPSEM)" 86
# D2: pixel UAV + discard: refused without the bit, compiled with it (mid-program cmsk frame: op575 R0H, copy U18/4, op14347 with no new pixwait)
rc0=$(run o_uavdisc 0 --uav-base 1); rc1=$(run o_uavdisc $UAVD --uav-base 1)
chk "uavdisc clear refused" "$rc0" 1; chk "uavdisc bit compiles" "$rc1" 0
chk "uavdisc frame" "$(grep -c 'op14347 #0x1000000, U18/4' $T/o_uavdisc.$UAVD/o_uavdisc.drv.s)" 1
chk "uavdisc one early pixwait" "$(grep -c 'op14764 #0x0, #0x1, #0x200' $T/o_uavdisc.$UAVD/o_uavdisc.drv.s)" 1
rm -rf $T; exit $fail
