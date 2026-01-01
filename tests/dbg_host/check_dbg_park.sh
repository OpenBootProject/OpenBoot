#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# The debug core's park routine (openboot/src/dbg/dbg_park.S, dbg_park.h) is run here for real on QEMU's aarch64 virt machine at EL2 with two cores: core 1 calls dbg_park(slot) on a
# copy of the position-independent routine at another address than it is linked at, core 0 sees the magic in the slot, no sign of core 1 afterwards, and core 1 still ON by PSCI; then core 0 writes the go word and the same core 1 runs the entry it names.
# The restarted core then parks a second time in the park pad (ABI 2, dbg_park_pad.inc: the routine in the text, only the magic and go word in the slot) and is
# restarted from it. Core 0 also runs dbg_park_probe: the probe pair in the slot runs with the MMU off and returns its marker, and a fetch that faults (beyond the physical address size) comes back
# through the real dbg_vectors.S guard path (instruction abort, return to x30) with 0.
# SKIP (success) when qemu-system-aarch64, clang or ld.lld is missing. Usage: check_dbg_park.sh
set -u
here=$(cd "$(dirname "$0")" && pwd)
src=$here/../../openboot/src
q=$here/park_qemu
out=$here/build/park_qemu
for t in qemu-system-aarch64 clang ld.lld; do
    command -v "$t" >/dev/null 2>&1 || { echo "check_dbg_park: SKIP ($t not installed)"; exit 0; }
done
mkdir -p "$out"
cc="clang --target=aarch64-none-elf -ffreestanding -fno-builtin -nostdlib -mgeneral-regs-only -mstrict-align -fno-stack-protector"
$cc -O0 -c -o "$out/park_test.o" "$q/park_test.c" || { echo "check_dbg_park: FAIL (compile)"; exit 1; }
$cc -I"$src" -c -o "$out/start.o" "$q/start.S" || { echo "check_dbg_park: FAIL (start.S)"; exit 1; }
$cc -c -o "$out/dbg_park.o" "$src/dbg/dbg_park.S" || { echo "check_dbg_park: FAIL (dbg_park.S)"; exit 1; }
$cc -c -o "$out/dbg_vectors.o" "$src/dbg/dbg_vectors.S" || { echo "check_dbg_park: FAIL (dbg_vectors.S)"; exit 1; }
ld.lld -T "$here/stub_qemu/link.ld" -o "$out/park_test.elf" "$out/start.o" "$out/park_test.o" "$out/dbg_park.o" "$out/dbg_vectors.o" || { echo "check_dbg_park: FAIL (link)"; exit 1; }
log=$out/qemu.log
timeout 60 qemu-system-aarch64 -M virt,virtualization=on -cpu cortex-a72 -smp 2 -m 1G -display none -monitor none -serial file:"$log" -kernel "$out/park_test.elf" >/dev/null 2>"$out/qemu.err"
rc=$?
if grep -q '^PASS$' "$log" 2>/dev/null; then
    echo "check_dbg_park: PASS ($(grep -c ': ok$' "$log") checks)"
    exit 0
fi
echo "check_dbg_park: FAIL (qemu rc=$rc)" >&2
cat "$log" "$out/qemu.err" >&2 2>/dev/null
exit 1
