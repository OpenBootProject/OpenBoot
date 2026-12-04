#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# Builds the dual-enforcement gate image (installer plan, task 3.1 hardware gate) and prints its path.
# The image is a write-capable build (NVME_NO_WRITE=0 with a throwaway gate id) with the write latch enforced and dual enforcement on
# (NVME_WLATCH=1 OB_DUAL_ENFORCE=1) on the mediated NVMe path (NVME_MED=1, S1 started at boot). OB_GATE_IGNORE_PARENT_SLOT=1 (gate images only; the Makefile refuses it
# for releases) makes the child discard any slot its parent forwards (banner `obslot: parent slot IGNORED (gate build)`), so the slot is empty whatever the installed
# parent holds and the latch can never open: no window is derived and nothing can be written. Expected console lines: `nvme: ns table: nsid=1 nsze=0x.. nguid=.. eui64=.. | nsid=2 ...`
# (one entry per namespace up to the controller NN, 3 on the Apple ANS; the window is bound to NSID 1) and `dual: refused old=ok|new=slot-empty`. OB_DUAL_ENFORCE refuses NVME_NO_WRITE=1,
# which is why the image is a write build with an empty latch.
#
# The OLD compiled check (the other half of the dual decision) judges the disk against the window constants of openboot/src/nvme_window_cfg.h. The public tree carries
# placeholders there, so an image built from it refuses `old=disk-guid` on a real disk. Give the constants of the disk under test (the S1 print of the partitioned disk,
# the file the maintainer's write builds use) in OB_WINDOW_CFG=<path of a nvme_window_cfg.h>: the image is built from a scratch copy of the committed HEAD in which only that
# header is replaced; the tracked file is never touched. The write identity flags are those of tools/install/build-install-object.sh write (NVME_NO_WRITE=0
# NVME_WRITE_GATE=<id>); tests/dbg_host/test_build_dual_gate_image.sh keeps the two in step.
# Build tools: the build renders images with Python (cairosvg, pillow, fonttools). Give the venv in OB_BUILD_VENV=<dir> (its bin/ goes first on PATH), or run the script with
# those modules importable; otherwise it stops with a clear message (AGENTS.md has the venv recipe).
# Running the image on a machine is a separate, explicit step (hw-run boot --kc-image --write-image-owner-ok "<reason>" with the same --flags).
# Usage: OB_WINDOW_CFG=<cfg.h> [OB_BUILD_VENV=<dir>] build_dual_gate_image.sh [output dir]   (default ./scratch/dual-gate; GATE_KEEP=1 keeps the scratch tree)
set -euo pipefail
here=$(cd "$(dirname "$0")/.." && pwd)
die() { echo "build_dual_gate_image: $*" >&2; exit 1; }
[ -z "${OB_BUILD_VENV:-}" ] || { [ -d "$OB_BUILD_VENV/bin" ] || die "OB_BUILD_VENV=$OB_BUILD_VENV has no bin/"; export PATH=$OB_BUILD_VENV/bin:$PATH; }
python3 -c 'import cairosvg, PIL, fontTools' 2>/dev/null || die "python3 cannot import cairosvg, pillow and fonttools: set OB_BUILD_VENV=<venv dir> (AGENTS.md: python3 -m venv ... && pip install cairosvg pillow fonttools pytest pyserial)"
cfg=${OB_WINDOW_CFG:-}
[ -n "$cfg" ] || die "OB_WINDOW_CFG=<nvme_window_cfg.h of the disk under test> is required: the public header holds placeholders, so the old compiled check would refuse disk-guid"
[ -f "$cfg" ] || die "OB_WINDOW_CFG=$cfg is not a file"
grep -q "define NVME_WINDOW_CFG_SET 1" "$cfg" || die "$cfg does not define NVME_WINDOW_CFG_SET"
for k in NVME_WINDOW_DISK_GUID NVME_WINDOW_ESP_GUID NVME_WINDOW_APPLE_DIGEST NVME_WINDOW_FIRST NVME_WINDOW_LAST; do
    grep -q "define $k " "$cfg" || die "$cfg lacks $k"
done
if git -C "$here" show HEAD:openboot/src/nvme_window_cfg.h | cmp -s - "$cfg"; then die "OB_WINDOW_CFG is the public placeholder header: give the constants of your own disk"; fi
sha=$(git -C "$here" rev-parse --short HEAD)
gate=dualgate-$sha
out=${1:-./scratch/dual-gate}
mkdir -p "$out"
tree=$(mktemp -d "$(cd "$out" && pwd)/.gate-src.XXXXXX")
[ -n "${GATE_KEEP:-}" ] || trap 'rm -rf "$tree"' EXIT
git -C "$here" archive HEAD | tar -x -C "$tree"
cp "$cfg" "$tree/openboot/src/nvme_window_cfg.h"
flags="NVME_MED=1 NVME_KC_BOOT_START=1 NVME_NO_WRITE=0 NVME_WRITE_GATE=$gate NVME_WLATCH=1 OB_DUAL_ENFORCE=1 OB_GATE_IGNORE_PARENT_SLOT=1"
# shellcheck disable=SC2086
make -C "$tree/openboot" -j"$(nproc)" USE_CLANG=1 MTFW_NONE=1 $flags build/openboot.bin
img=$tree/openboot/build/openboot.bin
txt=$(strings "$img")
grep -q "nvme: build NO_WRITE=0 gate=" <<<"$txt" || die "the image is not a write build"
grep -q "nvme: ns table:" <<<"$txt" || die "the image has no namespace table line"
grep -q "obslot: parent slot IGNORED" <<<"$txt" || die "the image does not ignore the parent slot"
grep -q "nvme: dual old=%s" <<<"$txt" || die "the image has no dual enforcement"
dst=$out/openboot-dual-gate-$sha.bin
cp "$img" "$dst"
echo "dual gate image: $(cd "$out" && pwd)/$(basename "$dst")"
echo "gate id: $gate"
echo "flags:   $flags"
echo "window:  $(md5sum < "$cfg" | cut -d' ' -f1) (md5 of the supplied nvme_window_cfg.h)"
echo "md5:     $(md5sum "$dst" | cut -d' ' -f1)"
