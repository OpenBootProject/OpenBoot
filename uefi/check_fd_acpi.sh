#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# Fails when a built OPENBOOT.fd does not carry the ACPI content a gate FD needs: the GTDT/MADT/SSDT code of
# OpenBootAcpiDxe exists only in an OPENBOOT_ACPI_MADT=1 build (the code that installs the MADT is the same block that
# installs the vxhci/vans/USBPT SSDTs, so their strings prove it). A gate FD built without the flag publishes no
# GTDT/MADT/SSDTs and Windows Boot Manager ends in a blue screen (G1 runs 1-3).
# usage: uefi/check_fd_acpi.sh [FV_DIR]   (default Build/OpenBoot-AArch64/${BUILD_TARGET:-RELEASE}_${EDK2_TOOLCHAIN:-CLANGDWARF}/FV)
# The FD's firmware volume is Tiano-compressed, so the script cuts the compressed payload out of OPENBOOT.fd itself,
# decompresses it with BaseTools TianoCompress (TIANOCOMPRESS=... overrides) and searches the result.
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
FV="${1:-$ROOT/Build/OpenBoot-AArch64/${BUILD_TARGET:-RELEASE}_${EDK2_TOOLCHAIN:-CLANGDWARF}/FV}"
TC="${TIANOCOMPRESS:-$ROOT/uefi/edk2/BaseTools/Source/C/bin/TianoCompress}"
TMP="$(mktemp -d)"; trap 'rm -rf "$TMP"' EXIT
[[ -f "$FV/OPENBOOT.fd" ]] || { echo "check_fd_acpi: FAIL no $FV/OPENBOOT.fd" >&2; exit 1; }
[[ -x "$TC" ]] || { echo "check_fd_acpi: FAIL no TianoCompress at $TC (build BaseTools or set TIANOCOMPRESS)" >&2; exit 1; }
COM=("$FV"/Ffs/*COMPACT/*SEC1.com)
[[ -f "${COM[0]}" ]] || { echo "check_fd_acpi: FAIL no compressed FV section under $FV/Ffs" >&2; exit 1; }

# The section holds a 9 byte header (size, type, uncompressed length, compression type) and then the stream that is
# stored verbatim in the FD.
python3 -I - "$FV/OPENBOOT.fd" "${COM[0]}" "$TMP/payload" <<'PY'
import sys
fd = open(sys.argv[1], "rb").read()
com = open(sys.argv[2], "rb").read()
payload = com[9:]
if fd.find(payload) < 0:
    sys.exit("check_fd_acpi: FAIL the compressed FV section is not inside OPENBOOT.fd (stale FD?)")
open(sys.argv[3], "wb").write(payload)
PY
"$TC" -d --uefi -q -o "$TMP/fv" "$TMP/payload" >/dev/null
[[ -s "$TMP/fv" ]] || { echo "check_fd_acpi: FAIL FV decompression gave nothing" >&2; exit 1; }

# Every string sits in the OPENBOOT_ACPI_MADT block of OpenBootAcpiDxe (Ssdt.c, SsdtAgx.c, OpenBootAcpiDxe.c).
FAIL=0
for s in "OpenBootAcpiDxe: vxhci ssdt" "OpenBootAcpiDxe: vans ssdt" "OpenBootAcpiDxe: usbpt ssdt XHC" "VXHCI   " "VANS    " "USBPT   " "WLANPT  " "OpenBootAcpiDxe: wlan: ecam" \
         "OpenBootAcpiDxe: agx ssdt window" "GPU0" "DSP0"; do
  if LC_ALL=C grep -aqF -- "$s" "$TMP/fv"; then echo "check_fd_acpi: ok   '$s'"; else echo "check_fd_acpi: MISSING '$s'" >&2; FAIL=1; fi
done
if [[ $FAIL != 0 ]]; then
  echo "check_fd_acpi: FAIL $FV/OPENBOOT.fd lacks the MADT/GTDT/SSDT code (incl. the AGX GPU0/DSP0 SSDT): rebuild with OPENBOOT_ACPI_MADT=1" >&2
  exit 1
fi
echo "check_fd_acpi: PASS $(sha256sum "$FV/OPENBOOT.fd" | cut -c1-16) (MADT/GTDT/vxhci/vans/USBPT/AGX SSDT code present in the FD)"
