#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# Configure and build OpenBootPkg with the pinned EDK II submodule.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
EDK2="$ROOT/uefi/edk2"
export WORKSPACE="$ROOT"
export CONF_PATH="$EDK2/Conf"
export PACKAGES_PATH="$ROOT/uefi:$EDK2"
export PYTHON_COMMAND="${PYTHON_COMMAND:-python3}"
export EDK2_TOOLCHAIN="${EDK2_TOOLCHAIN:-CLANGDWARF}"
export BUILD_TARGET="${BUILD_TARGET:-RELEASE}"

# The ACPI0007 processor devices ride on the MADT build (the SSDT code is inside the MADT block): refuse, before anything is built,
# the combination that would silently build nothing.
if [[ "${OPENBOOT_ACPI_CPUS:-0}" == "1" || "${OPENBOOT_ACPI_CPUS:-0}" == "TRUE" ]] &&
   [[ "${OPENBOOT_ACPI_MADT:-0}" != "1" && "${OPENBOOT_ACPI_MADT:-0}" != "TRUE" ]]; then
  echo "OPENBOOT_ACPI_CPUS=1 needs OPENBOOT_ACPI_MADT=1" >&2
  exit 1
fi

# With one vCPU (OPENBOOT_VGIC_SINGLE_CPU) the MADT carries one GICC, but the CPUS SSDT would still publish CpuCount ACPI0007 devices
# whose _UID 1.. match no MADT entry: refuse the combination.
if [[ "${OPENBOOT_ACPI_CPUS:-0}" == "1" || "${OPENBOOT_ACPI_CPUS:-0}" == "TRUE" ]] &&
   [[ "${OPENBOOT_VGIC_SINGLE_CPU:-0}" == "1" || "${OPENBOOT_VGIC_SINGLE_CPU:-0}" == "TRUE" ]]; then
  echo "OPENBOOT_ACPI_CPUS=1 cannot be combined with OPENBOOT_VGIC_SINGLE_CPU=1 (the MADT then has one GICC)" >&2
  exit 1
fi

# The PPTT describes the same CPUs as the ACPI0007 devices and reads the same record: refuse it without OPENBOOT_ACPI_CPUS.
if [[ "${OPENBOOT_ACPI_PPTT:-0}" == "1" || "${OPENBOOT_ACPI_PPTT:-0}" == "TRUE" ]] &&
   [[ "${OPENBOOT_ACPI_CPUS:-0}" != "1" && "${OPENBOOT_ACPI_CPUS:-0}" != "TRUE" ]]; then
  echo "OPENBOOT_ACPI_PPTT=1 needs OPENBOOT_ACPI_CPUS=1" >&2
  exit 1
fi

# _CPC and _PSD are objects of the CPUS SSDT: refuse OPENBOOT_ACPI_CPPC without OPENBOOT_ACPI_CPUS.
if [[ "${OPENBOOT_ACPI_CPPC:-0}" == "1" || "${OPENBOOT_ACPI_CPPC:-0}" == "TRUE" ]] &&
   [[ "${OPENBOOT_ACPI_CPUS:-0}" != "1" && "${OPENBOOT_ACPI_CPUS:-0}" != "TRUE" ]]; then
  echo "OPENBOOT_ACPI_CPPC=1 needs OPENBOOT_ACPI_CPUS=1" >&2
  exit 1
fi

# The Thunderbolt SSDT (OpenBootTbAcpiDxe) belongs to the MADT / SSDT set: refuse OPENBOOT_ACPI_TB without OPENBOOT_ACPI_MADT (the dsc
# !error says the same where EDK II runs).
if [[ "${OPENBOOT_ACPI_TB:-0}" == "1" || "${OPENBOOT_ACPI_TB:-0}" == "TRUE" ]] &&
   [[ "${OPENBOOT_ACPI_MADT:-0}" != "1" && "${OPENBOOT_ACPI_MADT:-0}" != "TRUE" ]]; then
  echo "OPENBOOT_ACPI_TB=1 needs OPENBOOT_ACPI_MADT=1" >&2
  exit 1
fi

# The DP event line and "dp-regs" are objects of the TB SSDT: refuse OPENBOOT_ACPI_TB_DP without OPENBOOT_ACPI_TB.
if [[ "${OPENBOOT_ACPI_TB_DP:-0}" == "1" || "${OPENBOOT_ACPI_TB_DP:-0}" == "TRUE" ]] &&
   [[ "${OPENBOOT_ACPI_TB:-0}" != "1" && "${OPENBOOT_ACPI_TB:-0}" != "TRUE" ]]; then
  echo "OPENBOOT_ACPI_TB_DP=1 needs OPENBOOT_ACPI_TB=1" >&2
  exit 1
fi

if [[ ! -f "$EDK2/edksetup.sh" ]]; then
  echo "Missing uefi/edk2; run: git submodule update --init uefi/edk2" >&2
  exit 1
fi
mkdir -p "$CONF_PATH"

# The compiled-in Secure Boot trust blobs come from PUBLIC certificates you supply (OB_SECUREBOOT_CERT_DIR with pk.cer, kek.cer, db.cer);
# the tree ships none. Missing input stops the build here; see docs/secure-boot-certs.md.
"$PYTHON_COMMAND" "$ROOT/uefi/OpenBootPkg/Tools/gen_secure_boot_certs.py"

# Nested sources needed by BaseTools and MdePkg's public include layout.
git -C "$EDK2" submodule update --init --depth 1 \
  BaseTools/Source/C/BrotliCompress/brotli \
  MdePkg/Library/BaseFdtLib/libfdt \
  MdePkg/Library/MipiSysTLib/mipisyst \
  MdeModulePkg/Library/BrotliCustomDecompressLib/brotli \
  MdeModulePkg/Universal/RegularExpressionDxe/oniguruma \
  SecurityPkg/DeviceSecurity/SpdmLib/libspdm

set +u
source "$EDK2/edksetup.sh" BaseTools
set -u
make -C "$EDK2/BaseTools" -j"${JOBS:-$(getconf _NPROCESSORS_ONLN)}"

BUILD_ARGS=(
  -p OpenBootPkg/OpenBootPkg.dsc
  -a AARCH64
  -t "$EDK2_TOOLCHAIN"
  -b "$BUILD_TARGET"
)
# The default is stage 1's UEFI_FD_BASE_DEFAULT (openboot/src/uefi_launch.h, the fallback and the M5 Pro's own base; stage 1 runs at the base the
# package header names, tools/obpack.py FD_BASE, so a different FD_BASE needs the same value there): the start of the free RAM the M5 Pro's
# carveout map leaves above 0x10100000000. An FD built for one base and staged at another is refused by SEC.
BUILD_ARGS+=(-D "FD_BASE=${FD_BASE:-0x10110000000}")
if [[ "${OPENBOOT_ACPI_DBG2:-0}" == "1" || "${OPENBOOT_ACPI_DBG2:-0}" == "TRUE" ]]; then
  BUILD_ARGS+=(-D "OPENBOOT_ACPI_DBG2=TRUE")
fi
if [[ "${OPENBOOT_KD_VUART:-0}" == "1" || "${OPENBOOT_KD_VUART:-0}" == "TRUE" ]]; then
  BUILD_ARGS+=(-D "OPENBOOT_KD_VUART=TRUE")
fi
if [[ "${OPENBOOT_ACPI_CPUS:-0}" == "1" || "${OPENBOOT_ACPI_CPUS:-0}" == "TRUE" ]]; then
  BUILD_ARGS+=(-D "OPENBOOT_ACPI_CPUS=TRUE")
fi
if [[ "${OPENBOOT_ACPI_PPTT:-0}" == "1" || "${OPENBOOT_ACPI_PPTT:-0}" == "TRUE" ]]; then
  BUILD_ARGS+=(-D "OPENBOOT_ACPI_PPTT=TRUE")
fi
if [[ "${OPENBOOT_ACPI_CPPC:-0}" == "1" || "${OPENBOOT_ACPI_CPPC:-0}" == "TRUE" ]]; then
  BUILD_ARGS+=(-D "OPENBOOT_ACPI_CPPC=TRUE")
fi
# Secure-boot capability (PHASE-A-PLAN 1): default OFF. When OFF the FD must stay
# byte-identical to the stock production build; OPENBOOT_SECURE_BOOT=1 enables it.
if [[ "${OPENBOOT_SECURE_BOOT:-0}" == "1" || "${OPENBOOT_SECURE_BOOT:-0}" == "TRUE" ]]; then
  BUILD_ARGS+=(-D "SECURE_BOOT_ENABLE=TRUE")
fi
if [[ "${OPENBOOT_ACPI_TB:-0}" == "1" || "${OPENBOOT_ACPI_TB:-0}" == "TRUE" ]]; then
  BUILD_ARGS+=(-D "OPENBOOT_ACPI_TB=TRUE")
fi
if [[ "${OPENBOOT_ACPI_TB_DP:-0}" == "1" || "${OPENBOOT_ACPI_TB_DP:-0}" == "TRUE" ]]; then
  BUILD_ARGS+=(-D "OPENBOOT_ACPI_TB_DP=TRUE")
fi
if [[ "${OPENBOOT_ACPI_MADT:-0}" == "1" || "${OPENBOOT_ACPI_MADT:-0}" == "TRUE" ]]; then
  BUILD_ARGS+=(-D "OPENBOOT_ACPI_MADT=TRUE")
  if [[ -n "${OPENBOOT_VGIC_GICD_BASE:-}" ]]; then
    BUILD_ARGS+=(-D "OPENBOOT_VGIC_GICD_BASE=$OPENBOOT_VGIC_GICD_BASE")
  fi
  if [[ "${OPENBOOT_VGIC_SINGLE_CPU:-0}" == "1" || "${OPENBOOT_VGIC_SINGLE_CPU:-0}" == "TRUE" ]]; then
    BUILD_ARGS+=(-D "OPENBOOT_VGIC_SINGLE_CPU=TRUE")
  fi
  if [[ "${MADT_FLAT_EFF_CLASS:-0}" == "1" || "${MADT_FLAT_EFF_CLASS:-0}" == "TRUE" ]]; then
    BUILD_ARGS+=(-D "MADT_FLAT_EFF_CLASS=TRUE")
  fi
fi
# One-line summary of the flags that decide what the FD publishes (a gate FD needs OPENBOOT_ACPI_MADT=1: without it
# no GTDT, MADT or SSDT exists and Windows Boot Manager ends in a blue screen). uefi/check_fd_acpi.sh proves the result.
echo "OpenBoot FD flags: FD_BASE=${FD_BASE:-0x10110000000} OPENBOOT_ACPI_MADT=${OPENBOOT_ACPI_MADT:-0} OPENBOOT_VGIC_GICD_BASE=${OPENBOOT_VGIC_GICD_BASE:-default} OPENBOOT_VGIC_SINGLE_CPU=${OPENBOOT_VGIC_SINGLE_CPU:-0} OPENBOOT_ACPI_DBG2=${OPENBOOT_ACPI_DBG2:-0} OPENBOOT_KD_VUART=${OPENBOOT_KD_VUART:-0} MADT_FLAT_EFF_CLASS=${MADT_FLAT_EFF_CLASS:-0} OPENBOOT_ACPI_CPUS=${OPENBOOT_ACPI_CPUS:-0} OPENBOOT_ACPI_PPTT=${OPENBOOT_ACPI_PPTT:-0} OPENBOOT_ACPI_CPPC=${OPENBOOT_ACPI_CPPC:-0} OPENBOOT_SECURE_BOOT=${OPENBOOT_SECURE_BOOT:-0} OPENBOOT_ACPI_TB=${OPENBOOT_ACPI_TB:-0} target=$BUILD_TARGET"
if [[ "${OPENBOOT_ACPI_MADT:-0}" != "1" && "${OPENBOOT_ACPI_MADT:-0}" != "TRUE" ]]; then
  echo "WARNING: OPENBOOT_ACPI_MADT is off: this FD publishes no MADT/GTDT/SSDTs and is not a gate FD" >&2
fi
build "${BUILD_ARGS[@]}"

OUT="$ROOT/Build/OpenBoot-AArch64/${BUILD_TARGET}_${EDK2_TOOLCHAIN}"
python3 "$ROOT/uefi/OpenBootPkg/Tools/FinalizeFirmware.py" \
  --fd "$OUT/FV/OPENBOOT.fd" \
  --sec-map "$OUT/FV/SECFV.Fv.map" \
  --sec-autogen "$OUT/AARCH64/OpenBootPkg/Sec/OpenBootSec/DEBUG/AutoGen.h" \
  --sec-image "$OUT/AARCH64/OpenBootSec.efi" \
  --edk2-revision "$(git -C "$EDK2" rev-parse HEAD)" \
  --output "$OUT/FV/OpenBootHandoff.json"
# SEC must fit the 64 KiB SECFV; this prints how much .text is left and fails when it is below the minimum.
bash "$ROOT/uefi/tests/check_sec_headroom.sh" "$OUT"
