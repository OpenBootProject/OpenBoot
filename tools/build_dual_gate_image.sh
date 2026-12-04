#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# Builds the dual-enforcement gate image (installer plan, task 3.1 hardware gate) and prints its path.
# The image is a write-capable build (NVME_NO_WRITE=0 with a throwaway gate id) with the write latch enforced and dual enforcement on
# (NVME_WLATCH=1 OB_DUAL_ENFORCE=1) on the mediated NVMe path (NVME_MED=1, S1 started at boot); it has no other options, so it is not a full
# dev profile: add the machine's usual options to --flags of hw-run when the run needs them. Booted as a sideloaded child of a parent whose install slot is empty, no window is derived, so the latch is
# latched empty and nothing can be written: the expected console lines are `nvme: nn=1 (controller NN=1, nsid 2 not active)` (the NSID 2 probe prints one "command failed with status 11" line, expected) and `dual: refused old=ok|new=slot-empty` (or the
# old check's reason in front). OB_DUAL_ENFORCE refuses to build with NVME_NO_WRITE=1, which is why the image is a write build with an empty latch.
# Running it on a machine is a separate, explicit step (hw-run boot --kc-image --write-image-owner-ok "<reason>" with the same --flags).
# Usage: build_dual_gate_image.sh [output dir]   (default ./scratch/dual-gate)
set -euo pipefail
here=$(cd "$(dirname "$0")/.." && pwd)
sha=$(git -C "$here" rev-parse --short HEAD)
gate=dualgate-$sha
out=${1:-./scratch/dual-gate}
flags="NVME_MED=1 NVME_KC_BOOT_START=1 NVME_NO_WRITE=0 NVME_WRITE_GATE=$gate NVME_WLATCH=1 OB_DUAL_ENFORCE=1 OB_GATE_IGNORE_PARENT_SLOT=1"
# shellcheck disable=SC2086
make -C "$here/openboot" -j"$(nproc)" USE_CLANG=1 MTFW_NONE=1 $flags build/openboot.bin
img=$here/openboot/build/openboot.bin
txt=$(strings "$img")
grep -q "nvme: build NO_WRITE=0 gate=" <<<"$txt" || { echo "build_dual_gate_image: the image is not a write build" >&2; exit 1; }
grep -q "nvme: nn=%u (controller NN=" <<<"$txt" || { echo "build_dual_gate_image: the image has no namespace count line" >&2; exit 1; }
grep -q "obslot: parent slot IGNORED" <<<"$txt" || { echo "build_dual_gate_image: the image does not ignore the parent slot" >&2; exit 1; }
grep -q "nvme: dual old=%s" <<<"$txt" || { echo "build_dual_gate_image: the image has no dual enforcement" >&2; exit 1; }
mkdir -p "$out"
dst=$out/openboot-dual-gate-$sha.bin
cp "$img" "$dst"
echo "dual gate image: $(cd "$out" && pwd)/$(basename "$dst")"
echo "gate id: $gate"
echo "flags:   $flags"
echo "md5:     $(md5sum "$dst" | cut -d' ' -f1)"
