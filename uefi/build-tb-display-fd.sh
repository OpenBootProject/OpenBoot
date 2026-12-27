#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# The standard dev firmware of the TB5 display path (docs-src/testing/tb5-display-gate.md): the production gate flag set of the M5 Pro plus the Thunderbolt SSDT
# with the DP event line (OPENBOOT_ACPI_TB=1 OPENBOOT_ACPI_TB_DP=1; 32 interrupts in each TBN _CRS and the `dp-regs` property). It pairs with an OB_TB_DISPLAY=1
# image (tools/hw-run/build-tb-display-image.sh) and with obtb 1.2.21.0 or later, which accepts 32 interrupts (an obtb that expects 31 refuses this FD: install the
# drivers BEFORE booting it). The default FD (uefi/build.sh without these switches) is not changed and stays byte-identical (uefi/tests/check_fd_tbacpi_identity.sh).
#   bash uefi/build-tb-display-fd.sh        needs OB_SECUREBOOT_CERT_DIR (public certificates), the EDK II toolchain (git submodule update --init uefi/edk2), clang, lld
# Output (under the repository root): Build/OpenBoot-AArch64/RELEASE_CLANGDWARF/FV/OPENBOOT.fd; its sha256 is printed, pass it to hw-run with --fd FILE --fd-ok "<reason>" (a firmware off
# SAFE_FDS needs the reason). The flag set is the one of the FD that carried the hardware runs of the display path (the production gate set + OPENBOOT_ACPI_TB_DP=1).
set -euo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
: "${OB_SECUREBOOT_CERT_DIR:?the public Secure Boot certificates are required (docs/secure-boot-certs.md)}"
export FD_BASE="${FD_BASE:-0x10110000000}"
export OPENBOOT_ACPI_MADT=1 OPENBOOT_VGIC_GICD_BASE=0x1F000000000
export OPENBOOT_ACPI_CPUS=1 OPENBOOT_ACPI_PPTT=1 OPENBOOT_ACPI_CPPC=1 OPENBOOT_SECURE_BOOT=1
export OPENBOOT_ACPI_TB=1 OPENBOOT_ACPI_TB_DP=1
bash "$HERE/build.sh"
bash "$HERE/check_fd_acpi.sh"
FD="$HERE/../Build/OpenBoot-AArch64/RELEASE_CLANGDWARF/FV/OPENBOOT.fd"
sha256sum "$FD"
