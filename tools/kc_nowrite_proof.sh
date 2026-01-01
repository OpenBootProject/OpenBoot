#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# The no-write proof of one kernel-collection-layout image (openboot-nobx-kc.macho, tools/tso-kc/link-kc.sh), the KC's nowrite_proof.sh:
#  1. NVME_GATE=1 check_nvme_nowrite.sh passes on <kc.elf>;
#  2. the image is that ELF: llvm-objcopy -O binary --strip-debug <kc.elf> with the R_AARCH64_RELATIVE entries pre-applied (tools/tso-kc/preapply_rela.py,
#     the step link-kc.sh runs) equals <kc.macho> byte for byte;
#  3. the image holds `nvme: write path compiled out` once and `nvme: build NO_WRITE=1` once.
# Prints one final line: `kc-nowrite-proof: PASS elf=<sha256 first 12> image=<sha256 first 12>` or `kc-nowrite-proof: FAIL <check|cmp|string>`.
# Usage: kc_nowrite_proof.sh <kc.elf> <kc.macho>
set -uo pipefail
here=$(cd "$(dirname "$0")" && pwd)
elf=${1:-}
img=${2:-}
objcopy=${LLVM_OBJCOPY:-llvm-objcopy}

fail() { echo "kc-nowrite-proof: FAIL $1"; exit 1; }
[ -f "$elf" ] && [ -f "$img" ] || { echo "usage: kc_nowrite_proof.sh <kc.elf> <kc.macho>" >&2; fail "check"; }

NVME_GATE=1 NVME_NOWRITE_ELF=$elf bash "$here/../tests/dbg_host/check_nvme_nowrite.sh" >&2 || fail check

tmp=$(mktemp)
trap 'rm -f "$tmp"' EXIT
"$objcopy" -O binary --strip-debug "$elf" "$tmp" && python3 -I "$here/../openboot/tools/tso-kc/preapply_rela.py" "$elf" "$tmp" >/dev/null && cmp -s "$tmp" "$img" || fail cmp

for s in 'nvme: write path compiled out' 'nvme: build NO_WRITE=1'; do
    [ "$(grep -aoF "$s" "$img" | wc -l)" = 1 ] || fail string
done

echo "kc-nowrite-proof: PASS elf=$(sha256sum "$elf" | cut -c1-12) image=$(sha256sum "$img" | cut -c1-12)"
