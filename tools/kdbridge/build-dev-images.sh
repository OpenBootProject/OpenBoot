#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# Builds the kernel-debug dev images (installed-Windows variant B, GPU guest on, KD virtual serial port) for kd over OBLink, from the worktree this file lives in.
#   bash tools/kdbridge/build-dev-images.sh [outdir]      (default ./scratch/h-artifacts/kd-oblink)
#
# Flag set = the installed object oblink-e007e24b2 (./scratch/obans/oblink-main-install-e007e24b2/flags.txt) with
#   removed : MON_DOCKCHANNEL=1 NATIVE_KIS=1 TICK_CONSOLE=1      (the native KIS monitor transport and its console relay; kd runs on OBLink)
#   changed : DBG_GADGET=0 -> DBG_GADGET=1                        (the OBLink gadget is the link)
#   changed : OB_SECUREBOOT_DEFAULT=1 -> 0                        (dev image: Secure Boot OFF for kernel debugging of the internal Windows)
#   added   : KD_VUART=1 plus the GPU-guest flags of installed2 variant B (AGX_EXT AGX_GUEST AGX_GUEST_DISK_OK AGX_LOG_IN_INFO)
#   kept    : OB_LINK=oblink OB_HOLD_PLAIN=2 OB_HPM_ARM=1 OB_HOLD_WIN_MS=8000 OB_HOLD_POLL=1 and the DWC3_* set of the installed object
# Compared with the earlier KIS-era BASE of this script (MON_DOCKCHANNEL=1 NATIVE_KIS=1 DBG_GADGET=0 ... TICK_CONSOLE=1) the OBLink link flags are added and the three native flags removed;
# KD_VUART is independent of the transport (DBG_CFG += KD_VUART), so the device source needs no change for kd over OBLink.
#
# Secure Boot rule: the *-KD images are for kernel-debug sessions and gate G1 only, are never installed, and every other boot of the internal Windows
# (G2, P6, P8, all other gates) uses the ordinary installed non-KD object with Secure Boot ON (latch armed).
# Disk write path: B-WRITE-KD has it (NVME_NO_WRITE=0, the same gate as the installed object), B-TWIN-KD is the no-write variant for the gates.
set -euo pipefail
WT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
OUT="${1:-./scratch/h-artifacts/kd-oblink}"
TAG="$(git -C "$WT" rev-parse --short=8 HEAD)"
BASE="USE_CLANG=1 ARCH=aarch64-linux-gnu EL2_GUEST_CPUS=0 USBPT=1 DCP_ZC=1 NVME_MED=0 ANS_NATIVE=1 DCP_ZC_MODE120=1 OB_STANDALONE=1 OB_HOLD=1 OB_SETTINGS_WRITE=1 DBG_GADGET=1 HWPROBE=1 SMC_INIT_PROBE=1 SMC_KEY_PROBE=1 SMC_PROBE_UI=1 CPUPERF_GUARD=1 CPUPERF_TSENS=1 CPUPERF_GTS_AUTO=1 CPUPERF_RAISE=1 CPUPERF_PSC_GATE=m5pro-integrated-20261114 CPUPERF_CPPC=1 CPUPERF_FANS=1 INPUT_SVC=tick TSO_GUEST=0 NVME_KC_BOOT_START=1 MEMDVFS=1 OB_SECUREBOOT_DEFAULT=0 WLAN_BOOT=1 WLAN_FN1=1 OB_LINK=oblink OB_HOLD_PLAIN=2 OB_HPM_ARM=1 OB_HOLD_WIN_MS=8000 OB_HOLD_POLL=1 DWC3_FROZEN_RECOVER=0 DWC3_WEDGE_RECOVER=1 DWC3_IN_KICK=0 DWC3_OUT_KICK=0 DWC3_IN_SIMPLE=1 DWC3_OUT_SIMPLE=1 DWC3_OUT_CHAIN=1 DWC3_OUT_MODE_DEFAULT=0 KD_VUART=1"
GPU_ON="AGX_EXT=1 AGX_GUEST=1 AGX_GUEST_DISK_OK=1 AGX_LOG_IN_INFO=1"
WR="NVME_NO_WRITE=0 NVME_WRITE_GATE=m5pro-ansnative-20261118"
TW="NVME_NO_WRITE=1"
build() { # name flags
  local name=$1 F=$2
  echo "=== $name: $F"
  cd "$WT/openboot"
  make clean $F >/dev/null
  make -j16 $F OPENBOOT_VERSION_TAG=$TAG build/openboot.bin build/openboot-raw.elf
  FLAGS="$F OPENBOOT_VERSION_TAG=$TAG" bash tools/tso-kc/link-kc.sh
  mkdir -p "$OUT/$name"
  cp build/openboot.bin build/openboot-raw.elf build/tso-kc/openboot-nobx-kc.macho build/tso-kc/openboot-nobx-kc.elf "$OUT/$name/"
  echo "$F OPENBOOT_VERSION_TAG=$TAG" > "$OUT/$name/FLAGS"
}
if [ "${KD_ONLY:-}" = "twin" ]; then
  build B-TWIN-KD "$BASE $GPU_ON $TW"
else
  build B-WRITE-KD "$BASE $GPU_ON $WR"
  build B-TWIN-KD  "$BASE $GPU_ON $TW"
fi
( cd "$OUT" && sha256sum */openboot.bin */openboot-nobx-kc.macho > SHA256SUMS-images )
echo ALLDONE
