#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# Builds the release-profile image (installer plan task 3.6, M2) and prints its path: OB_PROFILE=release, the one write-capable build, on the mediated NVMe path (NVME_MED=1, S1 started at
# boot, NVME_KC_BOOT_START=1). The same bytes for every machine: no gate id, no constants of any disk; the window is decided by the install slot alone (derive_window on the live GPT), and
# the write latch (enforced by the profile) opens only for it. The image carries the positive marker `ob-release-marker: profile=release v1` exactly once and the banner
# `nvme: build WRITE-CAPABLE profile=release` (then, with the slot decision, `nvme: build WRITE-CAPABLE profile=release lab-hold=<0|1> slot=<empty|id> window=<f>-<l>|refused <why>`).
# The empty-slot hardware gate (H2) runs this image with an empty slot and `hw-run --no-parent-slot`; the window run is `--write-image-owner-ok`. See docs-src/developers/nvme-write-gate-migration.md.
# The image is built from a scratch copy of the committed HEAD.
# Build tools: the build renders images with Python (cairosvg, pillow, fonttools). Give the venv in OB_BUILD_VENV=<dir> (its bin/ goes first on PATH), or run the script with
# those modules importable; otherwise it stops with a clear message (AGENTS.md has the venv recipe).
# Running the image on a machine is a separate, explicit step (tools/hw-run/hw-run boot --kc-image ..., see the hw-run classes in docs/hw-runs-standard.md).
# Usage: [OB_BUILD_VENV=<dir>] build_release_image.sh [output dir]   (default ./scratch/release; GATE_KEEP=1 keeps the scratch tree)
set -euo pipefail
here=$(cd "$(dirname "$0")/.." && pwd)
die() { echo "build_release_image: $*" >&2; exit 1; }
[ -z "${OB_BUILD_VENV:-}" ] || { [ -d "$OB_BUILD_VENV/bin" ] || die "OB_BUILD_VENV=$OB_BUILD_VENV has no bin/"; export PATH=$OB_BUILD_VENV/bin:$PATH; }
python3 -c 'import cairosvg, PIL, fontTools' 2>/dev/null || die "python3 cannot import cairosvg, pillow and fonttools: set OB_BUILD_VENV=<venv dir> (AGENTS.md: python3 -m venv ... && pip install cairosvg pillow fonttools pytest pyserial)"
case ${OB_SIDELOAD_OWN_PIN:-0} in 0) ;; *) die "OB_SIDELOAD_OWN_PIN is set in the environment: the release image never takes the N1 pin from its own slot (a lab switch)" ;; esac
sha=$(git -C "$here" rev-parse --short HEAD)
out=${1:-./scratch/release}
mkdir -p "$out"
tree=$(mktemp -d "$(cd "$out" && pwd)/.release-src.XXXXXX")
[ -n "${GATE_KEEP:-}" ] || trap 'rm -rf "$tree"' EXIT
git -C "$here" archive HEAD | tar -x -C "$tree"
flags="NVME_MED=1 NVME_KC_BOOT_START=1 OB_PROFILE=release"
# shellcheck disable=SC2086
make -C "$tree/openboot" -j"$(nproc)" USE_CLANG=1 MTFW_NONE=1 $flags build/openboot.bin
img=$tree/openboot/build/openboot.bin
txt=$(strings "$img")
grep -q "nvme: build WRITE-CAPABLE profile=release" <<<"$txt" || die "the image is not a release-profile build"
[ "$(grep -c "ob-release-marker: profile=release v1" <<<"$txt")" = 1 ] || die "the release marker is not in the image exactly once"
grep -q "nvme: ns table:" <<<"$txt" || die "the image has no namespace table line"
grep -q "nvme: slot window=" <<<"$txt" || die "the image has no slot window decision"
! grep -q "ob-sideload-own-pin: 1" <<<"$txt" || die "the image carries the own-pin marker (OB_SIDELOAD_OWN_PIN=1): not a release image"
dst=$out/openboot-release-$sha.bin
cp "$img" "$dst"
echo "release image: $(cd "$out" && pwd)/$(basename "$dst")"
echo "flags:   $flags"
echo "md5:     $(md5sum "$dst" | cut -d' ' -f1)"
