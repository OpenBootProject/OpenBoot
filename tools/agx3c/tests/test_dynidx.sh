#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# DYNIDX / MIN16ALU host test (DYNIDX.md): the fxc -> dxilconv driver containers of data/dynidx/ compile only with the bits (accept) and are refused with them clear (reject, R8).
#   RTC_PROBE=<rtc_probe built by tools/dxbcfe/build-host.sh with an agx_gg_bits() that reads $GGMASK> bash test_dynidx.sh
# default mask = the current AGX_GG_DEFAULT (printed by the tool below), plus the two bits by name.
set -u
R=${RTC_PROBE:?set RTC_PROBE}; D=$(dirname "$(readlink -f "$0")")./scratch/dynidx; fail=0
BASE=${GG_DEFAULT:?set GG_DEFAULT (e.g. 0x44000f01d01e00)}; DYN=${GG_DYNIDX:?}; M16=${GG_MIN16ALU:?}
with=$(python3 -c "print(hex($BASE|$DYN|$M16))"); nodyn=$(python3 -c "print(hex($BASE|$M16))"); nomin=$(python3 -c "print(hex($BASE|$DYN))")
chk() { # file stage mask want(OK|FAIL) label
  out=$(GGMASK=$3 "$R" "$2" "$D/$1" 2>&1 | tail -1); case $out in *": $4"*) echo "ok   $5 ($1)";; *) echo "FAIL $5 ($1): $out"; fail=1;; esac; }
for f in non-const-indexing.07.ps.5 hard-copy-prop.03.ps.5 srv-structuredbuffer.02.ps.5; do   # accept: constant-store table / written local array
  chk $f.drv.bin ps $with OK "accept with DYNIDX"; chk $f.drv.bin ps $BASE FAIL "reject without the bit"; chk $f.drv.bin ps $nodyn FAIL "reject with MIN16ALU only"; done
chk instance-id.00.vs.5.drv.bin vs $with OK "accept (vertex)"; chk instance-id.00.vs.5.drv.bin vs $BASE FAIL "reject without the bit (vertex)"
chk arithmetic-int-uniform.19.ps.5.drv.bin ps $with OK "accept min16 ALU"; chk arithmetic-int-uniform.19.ps.5.drv.bin ps $nomin FAIL "reject without MIN16ALU"; chk arithmetic-int-uniform.19.ps.5.drv.bin ps $BASE FAIL "reject without both"
exit $fail
