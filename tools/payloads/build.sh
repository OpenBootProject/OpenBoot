#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
set -euo pipefail
cd "$(dirname "$0")"
name=${1:?usage: build.sh PAYLOAD_NAME [OUTDIR [EXTRA_C...]]}
out=${2:-/tmp/openboot-payloads}
shift "$(( $# >= 2 ? 2 : 1 ))"
mkdir -p "$out"
objects=("$out/$name.o")
clang --target=aarch64-linux-gnu -std=gnu11 -O2 -ffreestanding -fno-builtin \
    -fno-stack-protector -fno-pic -fno-pie -mno-outline-atomics \
    -ffunction-sections -fdata-sections ${CFLAGS:-} -I. -c "$name.c" -o "$out/$name.o"
for source in "$@"; do
    object="$out/$(basename "${source%.c}").o"
    clang --target=aarch64-linux-gnu -std=gnu11 -O2 -ffreestanding -fno-builtin \
        -fno-stack-protector -fno-pic -fno-pie -mno-outline-atomics \
        -ffunction-sections -fdata-sections ${CFLAGS:-} -I. -c "$source" -o "$object"
    objects+=("$object")
done
ld.lld -nostdlib -static -T payload.ld -o "$out/$name.elf" "${objects[@]}"
llvm-objcopy -O binary "$out/$name.elf" "$out/$name.bin"
sha256sum "$out/$name.bin"
