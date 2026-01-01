#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# The relocation stub of `sideload image` is the one chainload_image uses (openboot/src/chainload_asm.S). Its copy loop is run here for real on
# QEMU's aarch64 virt machine, MMU off like the handover: the destination gets the image and the zero tail, nothing around it moves, x0 reaches
# the entry. SKIP (success) when qemu-system-aarch64, clang or ld.lld is missing. Usage: check_sideload_stub.sh
set -u
here=$(cd "$(dirname "$0")" && pwd)
src=$here/../../openboot/src
q=$here/stub_qemu
out=$here/build/stub_qemu
for t in qemu-system-aarch64 clang ld.lld; do
    command -v "$t" >/dev/null 2>&1 || { echo "check_sideload_stub: SKIP ($t not installed)"; exit 0; }
done
mkdir -p "$out"
cc="clang --target=aarch64-none-elf -ffreestanding -fno-builtin -nostdlib -mgeneral-regs-only -mstrict-align -fno-stack-protector"
$cc -O0 -c -o "$out/stub_test.o" "$q/stub_test.c" || { echo "check_sideload_stub: FAIL (compile)"; exit 1; }
$cc -c -o "$out/start.o" "$q/start.S" || { echo "check_sideload_stub: FAIL (start.S)"; exit 1; }
$cc -c -o "$out/chainload_asm.o" "$src/chainload_asm.S" || { echo "check_sideload_stub: FAIL (chainload_asm.S)"; exit 1; }
ld.lld -T "$q/link.ld" -o "$out/stub_test.elf" "$out/start.o" "$out/stub_test.o" "$out/chainload_asm.o" || { echo "check_sideload_stub: FAIL (link)"; exit 1; }
log=$out/qemu.log
timeout 60 qemu-system-aarch64 -M virt -cpu cortex-a72 -m 1G -display none -monitor none -serial file:"$log" -kernel "$out/stub_test.elf" >/dev/null 2>"$out/qemu.err"
rc=$?
if grep -q '^PASS$' "$log" 2>/dev/null; then
    echo "check_sideload_stub: PASS ($(grep -c ': ok$' "$log") checks, stub $(grep -m1 'stub bytes' "$log" | sed 's/.*0x0*//') bytes)"
    exit 0
fi
echo "check_sideload_stub: FAIL (qemu rc=$rc)" >&2
cat "$log" "$out/qemu.err" >&2 2>/dev/null
exit 1
