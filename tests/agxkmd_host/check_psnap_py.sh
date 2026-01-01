#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# SECS6: tools/secsnap/psnap.py against snapshot files written by test_secs6 (the real agx_gpu_s6_snap_read) and against hand-made line files; one verdict per scenario.
set -euo pipefail
cd "$(dirname "$0")"
root=$(cd ../.. && pwd)
mkdir -p build/chk
make -s build/chk/test_secs6 > /dev/null
d=$(mktemp -d)
trap 'rm -rf "$d"' EXIT
AGX_SECS6_OUT=$d build/chk/test_secs6 > "$d/run.log" 2>&1 || { cat "$d/run.log"; echo "check_psnap_py: test_secs6 failed"; exit 1; }
py=$root/tools/secsnap/psnap.py
want() { # <scenario> <verdict>
  local out; out=$(python3 -I "$py" "$d/$1_A.bin" "$d/$1_B.bin" "$d/$1_C.bin") || { echo "$out"; echo "check_psnap_py: $1: psnap.py failed"; exit 1; }
  echo "$out" | tail -1 | grep -qx "VERDICT: $2" || { echo "$out"; echo "check_psnap_py: $1: expected VERDICT: $2"; exit 1; }
}
want static STATIC
want ring RING
want notdrained NOTDRAINED
want idle IDLE-WRITER
want wrong PREDICATE-WRONG
want word IDLE-WRITER
python3 -I "$py" "$d/ring_A.bin" "$d/ring_B.bin" | grep -q "head 0x" || { echo "check_psnap_py: no per-state line"; exit 1; }
python3 -I "$py" "$d/ring_A.bin" "$d/ring_B.bin" | grep -q "UMA     slot 0 word 1" || { echo "check_psnap_py: no slot word diff"; exit 1; }
python3 -I "$py" "$d/ring_A.bin" "$d/ring_B.bin" | grep -q "UMAL    ring: " || { echo "check_psnap_py: no ring diff"; exit 1; }
# the line mode: a RING trace, a NOTDRAINED one, an idle writer, a g=0 line
l() { # when path ctx job h t g bad
  printf 'agx: psnap: n %s when %s path %s ctx %s job %s faults 0 | u0 00000000e4000200 %016x 0001000000008000 0000000000000000 00400001c8002400 0000000000000020 0000000000000000 0000000000000020 | g %s bad %s at 0 v 0000000000000000\n' "$1" "$2" "$3" "$4" "$5" $(( $7 << 32 | $6 )) "$8" "$9"
  printf 'agx: psnap: n %s | u1 00000000e4000200 %016x 0001000000008000 0000000000000000 00400001c8002400 0000000000000020 0000000000000000 0000000000000020 | h0 %x t0 %x h1 %x t1 %x | ring 11111111 blk 22222222 tab 33333333 pbd 4444%04x cx 55555555 hwm 66666666\n' "$1" $(( $7 << 32 | $6 )) "$6" "$7" "$6" "$7" "$5"
}
{ l 1 before r 2 1 0 32768 1 0; l 2 after r 2 1 144 32912 1 0; l 3 before c 3 2 144 32912 1 0; l 4 after c 3 2 400 33168 1 0; } > "$d/ring.txt"
out=$(python3 -I "$py" --lines "$d/ring.txt"); echo "$out" | tail -1 | grep -qx "VERDICT: RING" || { echo "$out"; echo "check_psnap_py: lines ring"; exit 1; }
echo "$out" | grep -q "^  r      2 " || { echo "$out"; echo "check_psnap_py: no transition row"; exit 1; }
{ l 1 before r 2 1 0 32768 1 0; l 2 after r 2 1 144 32900 1 0; } > "$d/nd.txt"
python3 -I "$py" --lines "$d/nd.txt" | tail -1 | grep -qx "VERDICT: NOTDRAINED" || { echo "check_psnap_py: lines notdrained"; exit 1; }
{ l 1 after r 2 1 144 32912 1 0; l 2 idle i 0 0 144 32912 1 0; l 3 idle i 0 0 160 32928 1 0; } > "$d/idle.txt"
python3 -I "$py" --lines "$d/idle.txt" | tail -1 | grep -qx "VERDICT: IDLE-WRITER" || { echo "check_psnap_py: lines idle"; exit 1; }
{ l 1 before r 2 1 0 32768 1 0; l 2 after r 2 1 0 32768 0 4; } > "$d/bad.txt"
python3 -I "$py" --lines "$d/bad.txt" | tail -1 | grep -qx "VERDICT: PREDICATE-WRONG" || { echo "check_psnap_py: lines g=0"; exit 1; }
python3 -I "$py" --lines "$d/missing.txt" > /dev/null 2>&1 && { echo "check_psnap_py: a missing file must fail"; exit 1; }
echo "check_psnap_py: PASS"
