#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# The no-write proof of one bootable image: the check on the ELF, the proof that the image is that ELF, and the compiled-out string in the image.
#  1. NVME_GATE=1 check_nvme_nowrite.sh passes on <raw.elf>;
#  2. llvm-objcopy -O binary --strip-debug <raw.elf> equals <image> byte for byte (the image is build/openboot.bin without LOGO,
#     build/openboot-asahi.bin with it; send exactly the file proved);
#  3. the image holds `nvme: write path compiled out` once and `nvme: build NO_WRITE=1` once.
# Prints one final line: `nowrite-proof: PASS elf=<sha256 first 12> image=<sha256 first 12>` or `nowrite-proof: FAIL <check|cmp|string>`.
# Usage: nowrite_proof.sh <raw.elf> <image>
set -uo pipefail
here=$(cd "$(dirname "$0")" && pwd)
elf=${1:-}
img=${2:-}
objcopy=${LLVM_OBJCOPY:-llvm-objcopy}

fail() { echo "nowrite-proof: FAIL $1"; exit 1; }
[ -f "$elf" ] && [ -f "$img" ] || { echo "usage: nowrite_proof.sh <raw.elf> <image>" >&2; fail "check"; }

NVME_GATE=1 NVME_NOWRITE_ELF=$elf bash "$here/../tests/dbg_host/check_nvme_nowrite.sh" >&2 || fail check

tmp=$(mktemp)
trap 'rm -f "$tmp"' EXIT
"$objcopy" -O binary --strip-debug "$elf" "$tmp" && cmp -s "$tmp" "$img" || fail cmp

for s in 'nvme: write path compiled out' 'nvme: build NO_WRITE=1'; do
    [ "$(grep -aoF "$s" "$img" | wc -l)" = 1 ] || fail string
done

echo "nowrite-proof: PASS elf=$(sha256sum "$elf" | cut -c1-12) image=$(sha256sum "$img" | cut -c1-12)"
