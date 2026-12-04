#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# Builds the slot-gate image (installer plan, hardware gate of task 3.1/3.5) and prints its path.
# The image is a write-capable build (NVME_NO_WRITE=0 with a throwaway gate id) with the write latch enforced (NVME_WLATCH=1) on the mediated NVMe path (NVME_MED=1, S1 started at
# boot). The window is decided by the install slot alone (derive_window on the live GPT); no constants of any disk are compiled in. OB_GATE_IGNORE_PARENT_SLOT=1 (gate images
# only; the Makefile refuses it for releases) makes the child discard any slot its parent forwards (banner `obslot: parent slot IGNORED (gate build)`), so the slot is empty
# whatever the installed parent holds and the latch can never open: no window is derived and nothing can be written. Expected console lines: `nvme: ns table: nsid=1 nsze=0x..
# nguid=.. eui64=.. | nsid=2 ...` (one entry per namespace up to the controller NN, 3 on the Apple ANS; the window is bound to NSID 1) and `nvme: slot window=refused slot-empty`.
# The write identity flags are those of tools/install/build-install-object.sh write (NVME_NO_WRITE=0 NVME_WRITE_GATE=<id>); tests/dbg_host/test_build_dual_gate_image.sh keeps the
# two in step. The image is built from a scratch copy of the committed HEAD.
# Build tools: the build renders images with Python (cairosvg, pillow, fonttools). Give the venv in OB_BUILD_VENV=<dir> (its bin/ goes first on PATH), or run the script with
# those modules importable; otherwise it stops with a clear message (AGENTS.md has the venv recipe).
# Running the image on a machine is a separate, explicit step (hw-run boot --kc-image --write-image-owner-ok "<reason>" with the same --flags).
# Usage: [OB_BUILD_VENV=<dir>] build_dual_gate_image.sh [output dir]   (default ./scratch/dual-gate; GATE_KEEP=1 keeps the scratch tree)
set -euo pipefail
here=$(cd "$(dirname "$0")/.." && pwd)
die() { echo "build_dual_gate_image: $*" >&2; exit 1; }
[ -z "${OB_BUILD_VENV:-}" ] || { [ -d "$OB_BUILD_VENV/bin" ] || die "OB_BUILD_VENV=$OB_BUILD_VENV has no bin/"; export PATH=$OB_BUILD_VENV/bin:$PATH; }
python3 -c 'import cairosvg, PIL, fontTools' 2>/dev/null || die "python3 cannot import cairosvg, pillow and fonttools: set OB_BUILD_VENV=<venv dir> (AGENTS.md: python3 -m venv ... && pip install cairosvg pillow fonttools pytest pyserial)"
sha=$(git -C "$here" rev-parse --short HEAD)
gate=dualgate-$sha
out=${1:-./scratch/dual-gate}
mkdir -p "$out"
tree=$(mktemp -d "$(cd "$out" && pwd)/.gate-src.XXXXXX")
[ -n "${GATE_KEEP:-}" ] || trap 'rm -rf "$tree"' EXIT
git -C "$here" archive HEAD | tar -x -C "$tree"
flags="NVME_MED=1 NVME_KC_BOOT_START=1 NVME_NO_WRITE=0 NVME_WRITE_GATE=$gate NVME_WLATCH=1 OB_GATE_IGNORE_PARENT_SLOT=1"
# shellcheck disable=SC2086
make -C "$tree/openboot" -j"$(nproc)" USE_CLANG=1 MTFW_NONE=1 $flags build/openboot.bin
img=$tree/openboot/build/openboot.bin
txt=$(strings "$img")
grep -q "nvme: build NO_WRITE=0 gate=" <<<"$txt" || die "the image is not a write build"
grep -q "nvme: ns table:" <<<"$txt" || die "the image has no namespace table line"
grep -q "obslot: parent slot IGNORED" <<<"$txt" || die "the image does not ignore the parent slot"
grep -q "nvme: slot window=" <<<"$txt" || die "the image has no slot window decision"
dst=$out/openboot-dual-gate-$sha.bin
cp "$img" "$dst"
echo "dual gate image: $(cd "$out" && pwd)/$(basename "$dst")"
echo "gate id: $gate"
echo "flags:   $flags"
echo "md5:     $(md5sum "$dst" | cut -d' ' -f1)"
