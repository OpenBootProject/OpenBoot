#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# The standard dev image of the TB5 display path (docs-src/testing/tb5-display-gate.md), built from the worktree this file lives in.
#   bash tools/hw-run/build-tb-display-image.sh [sideload|nowrite] [outdir]       (default: sideload, ./scratch/tb5-display)
#
# Both flavours are the installed-object family of flags with OB_TB_DISPLAY=1 (openboot/Makefile: DCP_ZC, OB_DCP_FLIP, OB_DCPX, OB_DCPX_AUTOMODE,
# OB_DCPX_DISP_XDR2, TB_SVC_PWR, TB_EDGE_P3, USBPT, USBPT_PHY_KICK=0, AGX_EXT, AGX_GUEST) plus TB_MON=1, the read-only bring-up monitor that the gate reads.
#   sideload  OB_PROFILE=release OB_LAB_HOLD=1 OB_SIDELOAD_OWN_PIN=1 AGX_GUEST_DISK_OK=1: the image of the runs that boot the internal Windows through the
#             hold window of the installed OpenBoot (hw-run --kc-image --shadow-slot ... --write-image-owner-ok). Never published (lab hold, own pin).
#   nowrite   OB_PROFILE=gate (NVME_NO_WRITE=1): no disk write path at all; for runs that must not be able to write.
# The same flag line goes to hw-run --flags (printed at the end and kept in <outdir>/<flavour>/FLAGS). The flip of the default (OB_TB_DISPLAY ?= 1) and the lift
# of the RELEASE errors are separate steps after the hardware gate (G1..G6).
set -euo pipefail
WT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
FLAVOUR="${1:-sideload}"
OUT="${2:-./scratch/tb5-display}"
BASE="USE_CLANG=1 ARCH=aarch64-linux-gnu EL2_GUEST_CPUS=0 NVME_MED=0 ANS_NATIVE=1 DCP_ZC_MODE120=1 OB_STANDALONE=1 OB_HOLD=1 DBG_GADGET=1 HWPROBE=1 SMC_INIT_PROBE=1 SMC_KEY_PROBE=1 SMC_PROBE_UI=1 CPUPERF_GUARD=1 CPUPERF_TSENS=1 CPUPERF_GTS_AUTO=1 CPUPERF_RAISE=1 CPUPERF_PSC_GATE=m5pro-integrated-20261114 CPUPERF_CPPC=1 CPUPERF_FANS=1 INPUT_SVC=tick TSO_GUEST=0 NVME_KC_BOOT_START=1 MEMDVFS=1 OB_SECUREBOOT_DEFAULT=1 WLAN_BOOT=1 WLAN_FN1=1 OB_LINK=oblink OB_HOLD_PLAIN=2 OB_HPM_ARM=1 OB_HOLD_WIN_MS=8000 OB_HOLD_POLL=1 DWC3_FROZEN_RECOVER=0 DWC3_WEDGE_RECOVER=1 DWC3_IN_KICK=0 DWC3_OUT_KICK=0 DWC3_IN_SIMPLE=1 DWC3_OUT_SIMPLE=1 DWC3_OUT_CHAIN=1 DWC3_OUT_MODE_DEFAULT=0 MTFW_NONE=1 TB_MON=1 OB_TB_DISPLAY=1"
case "$FLAVOUR" in
sideload) FLAGS="$BASE OB_PROFILE=release OB_LAB_HOLD=1 OB_SIDELOAD_OWN_PIN=1 AGX_GUEST_DISK_OK=1" ;;
nowrite) FLAGS="$BASE OB_PROFILE=gate NVME_NO_WRITE=1" ;;
*) echo "usage: $0 [sideload|nowrite] [outdir]" >&2; exit 64 ;;
esac
TAG="$(git -C "$WT" rev-parse --short=8 HEAD)"
cd "$WT/openboot"
make clean $FLAGS >/dev/null
make -j"$(nproc)" $FLAGS OPENBOOT_VERSION_TAG="$TAG" build/openboot.bin build/openboot-raw.elf
mkdir -p "$OUT/$FLAVOUR"
cp build/openboot.bin build/openboot-raw.elf "$OUT/$FLAVOUR/"
echo "$FLAGS OPENBOOT_VERSION_TAG=$TAG" > "$OUT/$FLAVOUR/FLAGS"
( cd "$OUT/$FLAVOUR" && sha256sum openboot.bin > SHA256SUMS )
echo "image: $OUT/$FLAVOUR/openboot.bin"
cat "$OUT/$FLAVOUR/SHA256SUMS"
echo "hw-run --flags: $FLAGS OPENBOOT_VERSION_TAG=$TAG"
