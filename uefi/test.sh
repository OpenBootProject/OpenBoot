#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
EDK2="${EDK2_DIR:-$EDK2}"
if [ ! -d "$EDK2/MdePkg/Include" ]; then
  echo "uefi/test.sh: no EDK2 tree at $EDK2 (set EDK2_DIR)" >&2
  exit 1
fi
# An external tree must be the commit the repository pins (the submodule gitlink). Only a tree that is itself
# a git checkout is compared; a plain copy without .git cannot be checked and is accepted.
if [ "$(git -C "$EDK2" rev-parse --show-toplevel 2>/dev/null || true)" = "$(cd "$EDK2" && pwd -P)" ]; then
  PIN="$(git -C "$ROOT" ls-tree HEAD uefi/edk2 | awk '{print $3}')"
  HAVE="$(git -C "$EDK2" rev-parse HEAD)"
  if [ -n "$PIN" ] && [ "$HAVE" != "$PIN" ]; then
    echo "uefi/test.sh: EDK2_DIR at $HAVE, the tree pins $PIN" >&2
    exit 1
  fi
fi
export EDK2
OUT="${TMPDIR:-/tmp}/openboot-uefi-host-tests"
mkdir -p "$OUT"
# the device table cpuspeed.c and edk2_handoff.c read: generated from devices/ as the firmware build does
mkdir -p "$OUT/devgen"
python3 -I "$ROOT/tools/devgen/devgen.py" --devices "$ROOT/devices" --out-dir "$OUT/devgen" > /dev/null
DEVTABLE=("$ROOT/openboot/src/devtable.c" "$OUT/devgen/devtable_data.c")
CFLAGS=(-std=c11 -fshort-wchar -DMDEPKG_NDEBUG -Wall -Wextra -Werror -Wno-macro-redefined -Wno-unused-parameter
  -I"$ROOT/uefi/OpenBootPkg/Include"
  -I"$EDK2/MdePkg/Include"
  -I"$EDK2/MdePkg/Include/X64")

clang "${CFLAGS[@]}" \
  "$ROOT/uefi/OpenBootPkg/Library/OpenBootHandoffLib/HandoffValidate.c" \
  "$ROOT/uefi/tests/test_handoff.c" -o "$OUT/test_handoff"
clang "${CFLAGS[@]}" -Wno-unused-function -DOPENBOOT_HANDOFF_SEC_LITE \
  "$ROOT/uefi/OpenBootPkg/Library/OpenBootHandoffLib/HandoffValidate.c" \
  "$ROOT/uefi/tests/test_handoff.c" -o "$OUT/test_handoff_sec_lite"
"$OUT/test_handoff_sec_lite"
clang "${CFLAGS[@]}" -I"$EDK2/ArmPkg/Include" \
  "$ROOT/uefi/OpenBootPkg/Library/OpenBootHandoffLib/HandoffValidate.c" \
  "$ROOT/uefi/tests/test_dxe_handoff.c" -o "$OUT/test_dxe_handoff"
"$OUT/test_dxe_handoff"
"$OUT/test_handoff"
clang "${CFLAGS[@]}" -I"$ROOT/openboot/src" \
  "$ROOT/uefi/OpenBootPkg/Library/OpenBootHandoffLib/HandoffValidate.c" \
  "$ROOT/uefi/OpenBootPkg/Library/OpenBootPMURtcLib/OpenBootPMURtcLib.c" \
  "$ROOT/openboot/src/edk2_handoff.c" \
  "$ROOT/openboot/src/devtopo.c" \
  "$ROOT/openboot/src/edk2_usbpt.c" \
  "$ROOT/openboot/src/cpuspeed.c" "${DEVTABLE[@]}" \
  "$ROOT/openboot/src/edid.c" \
  "$ROOT/openboot/src/psci.c" \
  "$ROOT/openboot/src/agx_ext.c" \
  "$ROOT/uefi/tests/test_handoff_bootesp.c" -o "$OUT/test_handoff_bootesp"
"$OUT/test_handoff_bootesp"
clang "${CFLAGS[@]}" -DEDK2_HANDOFF_WLAN -I"$ROOT/openboot/src" \
  "$ROOT/uefi/OpenBootPkg/Library/OpenBootHandoffLib/HandoffValidate.c" \
  "$ROOT/uefi/OpenBootPkg/Library/OpenBootPMURtcLib/OpenBootPMURtcLib.c" \
  "$ROOT/openboot/src/edk2_handoff.c" \
  "$ROOT/openboot/src/devtopo.c" \
  "$ROOT/openboot/src/edk2_usbpt.c" \
  "$ROOT/openboot/src/cpuspeed.c" "${DEVTABLE[@]}" \
  "$ROOT/openboot/src/edid.c" \
  "$ROOT/openboot/src/psci.c" \
  "$ROOT/openboot/src/agx_ext.c" \
  "$ROOT/uefi/tests/test_handoff_producer.c" -o "$OUT/test_handoff_producer"
"$OUT/test_handoff_producer"
clang -std=c11 -Wall -Wextra -Werror -I"$ROOT/uefi/OpenBootPkg/Include" \
  "$ROOT/uefi/tests/test_standalone_handoff.c" -o "$OUT/test_standalone_handoff"
"$OUT/test_standalone_handoff"
clang "${CFLAGS[@]}" -I"$EDK2/MdeModulePkg/Include" -I"$EDK2/ArmPkg/Include" \
  -I"$EDK2/UefiCpuPkg/Include" -I"$EDK2/ArmPlatformPkg/Include" \
  "$ROOT/uefi/OpenBootPkg/Library/OpenBootHandoffLib/HandoffValidate.c" \
  "$ROOT/uefi/tests/test_memory_init.c" -o "$OUT/test_memory_init"
"$OUT/test_memory_init"
clang "${CFLAGS[@]}" -I"$EDK2/MdeModulePkg/Include" \
  "$ROOT/uefi/OpenBootPkg/Drivers/OpenBootStorageDxe/OpenBootStorageDxe.c" \
  "$ROOT/uefi/tests/test_storage.c" -o "$OUT/test_storage"
"$OUT/test_storage"
clang "${CFLAGS[@]}" -I"$EDK2/MdeModulePkg/Include" -I"$EDK2/ArmPkg/Include" \
  "$ROOT/uefi/tests/test_boot_manager.c" -o "$OUT/test_boot_manager"
"$OUT/test_boot_manager"
clang "${CFLAGS[@]}" \
  -I"$EDK2/MdeModulePkg/Include" \
  -I"$EDK2/EmbeddedPkg/Include" \
  -I"$EDK2/ArmPkg/Include" \
  -include "$ROOT/uefi/tests/aic_pcd_stubs.h" \
  "$ROOT/uefi/OpenBootPkg/Drivers/OpenBootAicDxe/OpenBootAicDxe.c" \
  "$ROOT/uefi/tests/test_aic.c" -o "$OUT/test_aic"
"$OUT/test_aic"
clang "${CFLAGS[@]}" -I"$EDK2/MdeModulePkg/Include" \
  "$ROOT/uefi/OpenBootPkg/Drivers/OpenBootPmuEmuDxe/OpenBootPmuEmuDxe.c" \
  "$ROOT/uefi/tests/test_pmu_emu.c" -o "$OUT/test_pmu_emu"
"$OUT/test_pmu_emu"
clang "${CFLAGS[@]}" -I"$EDK2/MdeModulePkg/Include" \
  -I"$EDK2/ArmPkg/Include" \
  "$ROOT/uefi/OpenBootPkg/Library/OpenBootHandoffLib/HandoffValidate.c" \
  "$ROOT/uefi/OpenBootPkg/Library/OpenBootDmaLib/OpenBootDmaLib.c" \
  "$ROOT/uefi/OpenBootPkg/Drivers/OpenBootXhciPciDxe/OpenBootXhciPciDxe.c" \
  "$ROOT/uefi/tests/test_dma_pci.c" -o "$OUT/test_dma_pci"
"$OUT/test_dma_pci"
# OpenBootNvmeDxe runs against the real EL2 mediator: the pure units and the fake ANS are compiled with the openboot flags (their own
# headers, no EDK2) and linked to the EDK2-flavoured DXE and test.
NVME_OBJ="$OUT/nvme_vans"
mkdir -p "$NVME_OBJ"
for src in openboot/src/nvme_med.c openboot/src/nvme_med_io.c openboot/src/nvme_med_guard.c openboot/src/nvme_tcb.c openboot/src/dbg/dbg_util.c tests/dbg_host/fake_mem.c tests/dbg_host/fake_ans.c uefi/tests/vans_host.c; do
  clang -std=gnu11 -Wall -Wextra -Werror -Wno-unused-parameter -DDBG_HOST -DNVME_NO_WRITE=1 \
    -I"$ROOT/openboot/src" -I"$ROOT/include" -I"$ROOT/tests/dbg_host" -I"$ROOT/uefi/tests" \
    -c "$ROOT/$src" -o "$NVME_OBJ/$(basename "$src" .c).o"
done
clang "${CFLAGS[@]}" -UMDEPKG_NDEBUG -I"$EDK2/MdeModulePkg/Include" -I"$ROOT/uefi/tests" \
  -include "$ROOT/uefi/tests/vans_window_pcd_stubs.h" \
  "$ROOT/uefi/OpenBootPkg/Library/OpenBootHandoffLib/HandoffValidate.c" \
  "$ROOT/uefi/OpenBootPkg/Drivers/OpenBootNvmeDxe/OpenBootNvmeDxe.c" \
  "$ROOT/uefi/tests/test_nvme.c" "$NVME_OBJ"/*.o -o "$OUT/test_nvme"
"$OUT/test_nvme"
# OpenBootAnsDxe with the obans core it compiles (EDK2 flavour), against the register-level fake ANS of tests/obans_host/nrig.c (compiled with the
# host flags, guest RAM mapped at its own address).
ANS_OBJ="$OUT/ans_native"
mkdir -p "$ANS_OBJ"
clang -std=gnu11 -Wall -Wextra -Werror -Wno-unused-parameter -DDBG_HOST -DNVME_NO_WRITE=1 -DOBANS_NATIVE=1 -DNRIG_RAM_IDENTITY \
  -I"$ROOT/win/storage/obans/core" -I"$ROOT/openboot/src" -I"$ROOT/include" -I"$ROOT/tests/dbg_host" -I"$ROOT/tests/obans_host" \
  -c "$ROOT/tests/obans_host/nrig.c" -o "$ANS_OBJ/nrig.o"
ANS_DXE="$ROOT/uefi/OpenBootPkg/Drivers/OpenBootAnsDxe"
clang "${CFLAGS[@]}" -UMDEPKG_NDEBUG -Wno-unused-function -I"$EDK2/MdeModulePkg/Include" -I"$ROOT/uefi/tests" \
  -DDBG_HOST -DNVME_NO_WRITE=1 -DOBANS_NATIVE=1 -DNRIG_RAM_IDENTITY \
  -I"$ROOT/win/storage/obans/core" -I"$ROOT/openboot/src" -I"$ROOT/include" -I"$ROOT/tests/dbg_host" -I"$ROOT/tests/obans_host" \
  -include "$ROOT/uefi/tests/vans_window_pcd_stubs.h" \
  "$ROOT/uefi/OpenBootPkg/Library/OpenBootHandoffLib/HandoffValidate.c" \
  "$ANS_DXE/OpenBootAnsDxe.c" "$ANS_DXE"/Core*.c \
  "$ROOT/uefi/tests/test_ans_dxe.c" "$ANS_OBJ/nrig.o" -o "$OUT/test_ans_dxe"
"$OUT/test_ans_dxe"
# The SMBIOS Type 4 / Type 7 builders (SmbiosBuild.c): pure, no protocol.
clang "${CFLAGS[@]}" \
  "$ROOT/uefi/OpenBootPkg/Drivers/OpenBootSmbiosDxe/SmbiosBuild.c" \
  "$ROOT/uefi/tests/test_smbios.c" -o "$OUT/test_smbios"
"$OUT/test_smbios"
clang "${CFLAGS[@]}" -I"$EDK2/MdeModulePkg/Include" \
  -I"$EDK2/EmbeddedPkg/Include" \
  -I"$EDK2/ArmPkg/Include" \
  "$ROOT/uefi/OpenBootPkg/Library/OpenBootHandoffLib/HandoffValidate.c" \
  "$ROOT/uefi/OpenBootPkg/Library/OpenBootPMURtcLib/OpenBootPMURtcLib.c" \
  "$ROOT/uefi/OpenBootPkg/Library/OpenBootRealTimeClockLib/OpenBootRealTimeClockLib.c" \
  "$EDK2/EmbeddedPkg/Library/TimeBaseLib/TimeBaseLib.c" \
  "$ROOT/uefi/tests/test_rtc.c" -o "$OUT/test_rtc"
"$OUT/test_rtc"
clang "${CFLAGS[@]}" \
  "$ROOT/uefi/OpenBootPkg/Library/OpenBootQspiLib/OpenBootQspiLib.c" \
  "$ROOT/uefi/tests/qspi_mock.c" \
  "$ROOT/uefi/tests/test_qspi.c" -o "$OUT/test_qspi"
"$OUT/test_qspi"
clang "${CFLAGS[@]}" -DNO_MSABI_VA_FUNCS \
  -include "$ROOT/uefi/tests/nvstore_pcd_stubs.h" \
  -I"$EDK2/MdeModulePkg/Include" \
  -I"$EDK2/EmbeddedPkg/Include" \
  "$ROOT/uefi/OpenBootPkg/Library/OpenBootHandoffLib/HandoffValidate.c" \
  "$ROOT/uefi/OpenBootPkg/Library/OpenBootQspiLib/OpenBootQspiLib.c" \
  "$ROOT/uefi/OpenBootPkg/Library/OpenBootVariableFlashInfoLib/OpenBootVariableFlashInfoLib.c" \
  "$ROOT/uefi/OpenBootPkg/Drivers/OpenBootNvStoreDxe/OpenBootNvStoreDxe.c" \
  "$ROOT/uefi/tests/qspi_mock.c" \
  "$ROOT/uefi/tests/test_nvstore.c" -o "$OUT/test_nvstore"
"$OUT/test_nvstore"
# The vxhci SSDT: Ssdt.c over the real AmlLib and AcpiHelperLib (DynamicTablesPkg) compiled for the host.
# amllib_host_shim.c supplies the BaseLib/BaseMemoryLib/MemoryAllocationLib symbols on libc; the one fixed PCD AmlLib
# reads (PcdDevelopmentPlatformRelaxations, default 0) is an -include'd macro.
AML_DIR="$EDK2/DynamicTablesPkg/Library/Common/AmlLib"
AML_OBJ="$OUT/amllib"
mkdir -p "$AML_OBJ"
printf '#define PcdGet64(x) 0ULL\n' > "$AML_OBJ/pcd.h"
AML_CFLAGS=(-std=c11 -fshort-wchar -DMDEPKG_NDEBUG -DNO_MSABI_VA_FUNCS -w -include Uefi.h -include "$AML_OBJ/pcd.h"
  -I"$EDK2/MdePkg/Include" -I"$EDK2/MdePkg/Include/X64"
  -I"$EDK2/DynamicTablesPkg" -I"$EDK2/DynamicTablesPkg/Include" -I"$AML_DIR")
AML_OBJS=()
while read -r src; do
  obj="$AML_OBJ/$(echo "$src" | tr / _).o"
  clang "${AML_CFLAGS[@]}" -DAML_HANDLE -c "$AML_DIR/$src" -o "$obj"
  AML_OBJS+=("$obj")
done < <(sed -n 's/^[[:space:]]*\([A-Za-z/]*\.c\)[[:space:]]*$/\1/p' "$AML_DIR/AmlLib.inf" | tr -d '\r')
clang "${AML_CFLAGS[@]}" -c "$EDK2/DynamicTablesPkg/Library/Common/AcpiHelperLib/AcpiHelper.c" -o "$AML_OBJ/AcpiHelper.o"
AML_OBJS+=("$AML_OBJ/AcpiHelper.o")
clang "${CFLAGS[@]}" -I"$EDK2/MdeModulePkg/Include" -I"$EDK2/DynamicTablesPkg/Include" \
  -DOPENBOOT_ACPI_MADT \
  -I"$ROOT/uefi/OpenBootPkg/Drivers/OpenBootAcpiDxe" \
  "$ROOT/uefi/OpenBootPkg/Drivers/OpenBootAcpiDxe/AcpiTable.c" \
  "$ROOT/uefi/OpenBootPkg/Drivers/OpenBootAcpiDxe/Ssdt.c" \
  "$ROOT/uefi/tests/amllib_host_shim.c" "${AML_OBJS[@]}" \
  "$ROOT/uefi/tests/test_ssdt.c" -o "$OUT/test_ssdt"
"$OUT/test_ssdt"
# The CPUS SSDT (ACPI0007 processor devices, CpuSsdt.c) over the same AmlLib objects; OPENBOOT_AML_OUT=<dir> also dumps CPUS.aml.
clang "${CFLAGS[@]}" -I"$EDK2/MdeModulePkg/Include" -I"$EDK2/DynamicTablesPkg/Include" \
  -DOPENBOOT_ACPI_MADT \
  -I"$ROOT/uefi/OpenBootPkg/Drivers/OpenBootAcpiDxe" \
  "$ROOT/uefi/OpenBootPkg/Drivers/OpenBootAcpiDxe/AcpiTable.c" \
  "$ROOT/uefi/OpenBootPkg/Drivers/OpenBootAcpiDxe/CpuSsdt.c" \
  "$ROOT/uefi/tests/amllib_host_shim.c" "${AML_OBJS[@]}" \
  "$ROOT/uefi/tests/test_cpu_ssdt.c" -o "$OUT/test_cpu_ssdt"
# The PPTT (Pptt.c) against the real MADT generator (Madt.c): default class mapping and the flat A/B build must give the same PPTT.
for FLAT in "" "-DOPENBOOT_MADT_FLAT_EFF_CLASS"; do
  clang "${CFLAGS[@]}" -I"$EDK2/MdeModulePkg/Include" \
    -DOPENBOOT_ACPI_MADT -DOPENBOOT_ACPI_CPUS -DOPENBOOT_ACPI_PPTT $FLAT \
    -I"$ROOT/uefi/OpenBootPkg/Drivers/OpenBootAcpiDxe" \
    "$ROOT/uefi/OpenBootPkg/Drivers/OpenBootAcpiDxe/AcpiTable.c" \
    "$ROOT/uefi/OpenBootPkg/Drivers/OpenBootAcpiDxe/Madt.c" \
    "$ROOT/uefi/OpenBootPkg/Drivers/OpenBootAcpiDxe/Pptt.c" \
    "$ROOT/uefi/tests/test_pptt.c" -o "$OUT/test_pptt${FLAT:+_flat}"
  "$OUT/test_pptt${FLAT:+_flat}"
done
"$OUT/test_cpu_ssdt"
# Stage 2: _CPC and _PSD under the same devices. test_cpu_ssdt must still pass with the flag (records
# without CPPC_VALID build the plain table); test_cppc_ssdt checks the objects, and its flag-off build checks that a CPPC_VALID record
# builds the plain table without the flag. cppc_model_ref.c exports the openboot/src/cppc_model.h constants (openboot flags, no EDK2).
# OPENBOOT_AML_OUT=<dir> also dumps CPPC.aml (input of uefi/tests/check_aml_winbuild.sh).
CPPC_OBJ="$OUT/cppc_model_ref.o"
clang -std=gnu11 -Wall -Wextra -Werror -DDBG_HOST -I"$ROOT/openboot/src" -I"$ROOT/include" \
  -c "$ROOT/uefi/tests/cppc_model_ref.c" -o "$CPPC_OBJ"
clang "${CFLAGS[@]}" -I"$EDK2/MdeModulePkg/Include" -I"$EDK2/DynamicTablesPkg/Include" \
  -DOPENBOOT_ACPI_MADT -DOPENBOOT_ACPI_CPPC \
  -I"$ROOT/uefi/OpenBootPkg/Drivers/OpenBootAcpiDxe" \
  "$ROOT/uefi/OpenBootPkg/Drivers/OpenBootAcpiDxe/AcpiTable.c" \
  "$ROOT/uefi/OpenBootPkg/Drivers/OpenBootAcpiDxe/CpuSsdt.c" \
  "$ROOT/uefi/tests/amllib_host_shim.c" "${AML_OBJS[@]}" \
  "$ROOT/uefi/tests/test_cpu_ssdt.c" -o "$OUT/test_cpu_ssdt_cppc"
"$OUT/test_cpu_ssdt_cppc"
for CPPC in "" "-DOPENBOOT_ACPI_CPPC"; do
  clang "${CFLAGS[@]}" -I"$EDK2/MdeModulePkg/Include" -I"$EDK2/DynamicTablesPkg/Include" \
    -DOPENBOOT_ACPI_MADT $CPPC \
    -I"$ROOT/uefi/OpenBootPkg/Drivers/OpenBootAcpiDxe" \
    "$ROOT/uefi/OpenBootPkg/Drivers/OpenBootAcpiDxe/AcpiTable.c" \
    "$ROOT/uefi/OpenBootPkg/Drivers/OpenBootAcpiDxe/CpuSsdt.c" \
    "$ROOT/uefi/tests/amllib_host_shim.c" "${AML_OBJS[@]}" "$CPPC_OBJ" \
    "$ROOT/uefi/tests/test_cppc_ssdt.c" -o "$OUT/test_cppc_ssdt${CPPC:+_on}"
  "$OUT/test_cppc_ssdt${CPPC:+_on}"
done
# The SMC telemetry thermal zones (SmcTelemSsdtBuild, OPENBOOT_EXT_SMCTELEM): header, patched OperationRegion address, constants against openboot/src/smc_telem.h, no trip points,
# refusals, and an iasl round trip (iasl from IASL or PATH; skipped with a message when absent).
clang "${CFLAGS[@]}" -I"$EDK2/MdeModulePkg/Include" -I"$EDK2/DynamicTablesPkg/Include" -I"$ROOT/openboot/src" \
  -DOPENBOOT_ACPI_MADT \
  -DSMCTEL_ASL_PATH="\"$ROOT/uefi/OpenBootPkg/Drivers/OpenBootAcpiDxe/SmcTelem.asl\"" \
  -I"$ROOT/uefi/OpenBootPkg/Drivers/OpenBootAcpiDxe" \
  "$ROOT/uefi/OpenBootPkg/Drivers/OpenBootAcpiDxe/AcpiTable.c" \
  "$ROOT/uefi/OpenBootPkg/Drivers/OpenBootAcpiDxe/SmcTelemSsdt.c" \
  "$ROOT/uefi/tests/amllib_host_shim.c" "${AML_OBJS[@]}" \
  "$ROOT/uefi/tests/test_smctelem_ssdt.c" -o "$OUT/test_smctelem_ssdt"
"$OUT/test_smctelem_ssdt"
# The battery and AC adapter of the same window (SmcBatterySsdtBuild): the blob, and its methods run by acpiexec over scripted page contents (ACPIEXEC or PATH;
# skipped with a message when absent).
clang "${CFLAGS[@]}" -I"$EDK2/MdeModulePkg/Include" -I"$EDK2/DynamicTablesPkg/Include" \
  -DOPENBOOT_ACPI_MADT \
  -DSMCBAT_ASL_PATH="\"$ROOT/uefi/OpenBootPkg/Drivers/OpenBootAcpiDxe/SmcBattery.asl\"" \
  -I"$ROOT/uefi/OpenBootPkg/Drivers/OpenBootAcpiDxe" \
  "$ROOT/uefi/OpenBootPkg/Drivers/OpenBootAcpiDxe/AcpiTable.c" \
  "$ROOT/uefi/OpenBootPkg/Drivers/OpenBootAcpiDxe/SmcBatterySsdt.c" \
  "$ROOT/uefi/tests/amllib_host_shim.c" "${AML_OBJS[@]}" \
  "$ROOT/uefi/tests/test_smcbat_ssdt.c" -o "$OUT/test_smcbat_ssdt"
"$OUT/test_smcbat_ssdt"
python3 -I "$ROOT/uefi/tests/test_smcbat_aml.py"
# The Thunderbolt SSDT driver (OpenBootTbAcpiDxe, OPENBOOT_ACPI_TB FDs): header check, refusal without SMP/AIC records, one install, failed install
# not fatal, and TbAcpi.asl compiled by iasl equal to the blob from offset 36 on (iasl from IASL or PATH; skipped with a message when absent).
clang "${CFLAGS[@]}" -I"$EDK2/MdeModulePkg/Include" \
  -DTBACPI_ASL_PATH="\"$ROOT/uefi/OpenBootPkg/Drivers/OpenBootAcpiDxe/TbAcpi/TbAcpi.asl\"" \
  -I"$ROOT/uefi/OpenBootPkg/Drivers/OpenBootTbAcpiDxe" \
  "$ROOT/uefi/OpenBootPkg/Drivers/OpenBootTbAcpiDxe/TbAcpiDxe.c" \
  "$ROOT/uefi/OpenBootPkg/Drivers/OpenBootTbAcpiDxe/TbAcpiPatch.c" \
  "$ROOT/uefi/OpenBootPkg/Drivers/OpenBootTbAcpiDxe/TbAcpiAml.c" \
  "$ROOT/uefi/tests/tbacpi_dxe_host_shim.c" "$ROOT/uefi/tests/test_tbacpi_dxe.c" -o "$OUT/test_tbacpi_dxe"
"$OUT/test_tbacpi_dxe"
# The same with OPENBOOT_ACPI_TB_DP (the -D OB_TB_DP table with the DP event line and "dp-regs", the DP patch and record rules).
clang "${CFLAGS[@]}" -I"$EDK2/MdeModulePkg/Include" -DOPENBOOT_ACPI_TB_DP \
  -DTBACPI_ASL_PATH="\"$ROOT/uefi/OpenBootPkg/Drivers/OpenBootAcpiDxe/TbAcpi/TbAcpi.asl\"" \
  -I"$ROOT/uefi/OpenBootPkg/Drivers/OpenBootTbAcpiDxe" \
  "$ROOT/uefi/OpenBootPkg/Drivers/OpenBootTbAcpiDxe/TbAcpiDxe.c" \
  "$ROOT/uefi/OpenBootPkg/Drivers/OpenBootTbAcpiDxe/TbAcpiPatch.c" \
  "$ROOT/uefi/OpenBootPkg/Drivers/OpenBootTbAcpiDxe/TbAcpiAml.c" \
  "$ROOT/uefi/tests/tbacpi_dxe_host_shim.c" "$ROOT/uefi/tests/test_tbacpi_dxe.c" -o "$OUT/test_tbacpi_dxe_dp"
"$OUT/test_tbacpi_dxe_dp"
# The \_SB._OSC SSDT (CpusOscSsdtBuild, OPENBOOT_ACPI_CPPC): header, patched OperationRegion address, refusals, and an iasl round trip
# (iasl from IASL or PATH; skipped with a message when absent).
clang "${CFLAGS[@]}" -I"$EDK2/MdeModulePkg/Include" -I"$EDK2/DynamicTablesPkg/Include" \
  -DOPENBOOT_ACPI_MADT -DOPENBOOT_ACPI_CPPC \
  -DOSC_ASL_PATH="\"$ROOT/uefi/OpenBootPkg/Drivers/OpenBootAcpiDxe/CpusOsc.asl\"" \
  -I"$ROOT/uefi/OpenBootPkg/Drivers/OpenBootAcpiDxe" \
  "$ROOT/uefi/OpenBootPkg/Drivers/OpenBootAcpiDxe/AcpiTable.c" \
  "$ROOT/uefi/OpenBootPkg/Drivers/OpenBootAcpiDxe/CpuSsdt.c" \
  "$ROOT/uefi/tests/amllib_host_shim.c" "${AML_OBJS[@]}" \
  "$ROOT/uefi/tests/test_cppc_osc.c" -o "$OUT/test_cppc_osc"
"$OUT/test_cppc_osc"
clang "${CFLAGS[@]}" -I"$EDK2/MdeModulePkg/Include" \
  "$ROOT/uefi/OpenBootPkg/Library/OpenBootHandoffLib/HandoffValidate.c" \
  "$ROOT/uefi/OpenBootPkg/Drivers/OpenBootAcpiDxe/AcpiTable.c" \
  "$ROOT/uefi/OpenBootPkg/Drivers/OpenBootAcpiDxe/Gtdt.c" \
  "$ROOT/uefi/OpenBootPkg/Drivers/OpenBootAcpiDxe/OpenBootAcpiDxe.c" \
  "$ROOT/uefi/OpenBootPkg/Drivers/OpenBootAcpiDxe/AcpiDbg2.c" \
  "$ROOT/uefi/tests/test_acpi.c" -o "$OUT/test_acpi"
"$OUT/test_acpi"
clang "${CFLAGS[@]}" -I"$EDK2/MdeModulePkg/Include" -I"$EDK2/ArmPkg/Include" \
  "$ROOT/uefi/OpenBootPkg/Library/OpenBootHandoffLib/HandoffValidate.c" \
  "$ROOT/uefi/OpenBootPkg/Library/OpenBootResetSystemLib/OpenBootResetSystemLib.c" \
  "$ROOT/uefi/OpenBootPkg/Drivers/OpenBootRuntimeDxe/OpenBootRuntimeDxe.c" \
  "$ROOT/uefi/tests/test_runtime.c" -o "$OUT/test_runtime"
"$OUT/test_runtime"
clang "${CFLAGS[@]}" -UMDEPKG_NDEBUG -I"$EDK2/MdeModulePkg/Include" \
  "$ROOT/uefi/tests/test_efi_trace.c" -o "$OUT/test_efi_trace"
"$OUT/test_efi_trace"
clang "${CFLAGS[@]}" -I"$EDK2/MdeModulePkg/Include" -I"$EDK2/ArmPkg/Include" \
  "$ROOT/uefi/OpenBootPkg/Library/OpenBootResetSystemLib/OpenBootResetSystemLib.c" \
  "$ROOT/uefi/tests/test_reset.c" -o "$OUT/test_reset"
"$OUT/test_reset"
clang "${CFLAGS[@]}" \
  "$ROOT/uefi/OpenBootPkg/Library/OpenBootAnsStartLib/OpenBootAnsStartLib.c" \
  "$ROOT/uefi/tests/test_ans_start.c" -o "$OUT/test_ans_start"
"$OUT/test_ans_start"
clang "${CFLAGS[@]}" \
  "$ROOT/uefi/OpenBootPkg/Library/OpenBootPMURtcLib/OpenBootPMURtcLib.c" \
  "$ROOT/uefi/tests/test_rtc_epoch.c" -o "$OUT/test_rtc_epoch"
"$OUT/test_rtc_epoch"
clang "${CFLAGS[@]}" -I"$EDK2/MdeModulePkg/Include" \
  "$ROOT/uefi/OpenBootPkg/Library/OpenBootHandoffLib/HandoffValidate.c" \
  "$ROOT/uefi/OpenBootPkg/Drivers/OpenBootAcpiDxe/AcpiTable.c" \
  "$ROOT/uefi/OpenBootPkg/Drivers/OpenBootAcpiDxe/Gtdt.c" \
  "$ROOT/uefi/OpenBootPkg/Drivers/OpenBootAcpiDxe/OpenBootAcpiDxe.c" \
  "$ROOT/uefi/tests/test_gtdt.c" -o "$OUT/test_gtdt"
"$OUT/test_gtdt"
# The virtual-GIC build publishes the timers as vGIC PPIs 30/27 whatever the AIC extension says.
clang "${CFLAGS[@]}" -I"$EDK2/MdeModulePkg/Include" \
  -DOPENBOOT_ACPI_MADT \
  "$ROOT/uefi/OpenBootPkg/Library/OpenBootHandoffLib/HandoffValidate.c" \
  "$ROOT/uefi/OpenBootPkg/Drivers/OpenBootAcpiDxe/AcpiTable.c" \
  "$ROOT/uefi/OpenBootPkg/Drivers/OpenBootAcpiDxe/Gtdt.c" \
  "$ROOT/uefi/OpenBootPkg/Drivers/OpenBootAcpiDxe/OpenBootAcpiDxe.c" \
  "$ROOT/uefi/OpenBootPkg/Drivers/OpenBootAcpiDxe/Madt.c" \
  "$ROOT/uefi/tests/test_gtdt.c" -o "$OUT/test_gtdt_vgic"
"$OUT/test_gtdt_vgic"
# Boot logo (BGRT): the pure helpers and the generated payload.
BL="$ROOT/uefi/OpenBootPkg/Drivers/OpenBootBootLogoDxe"
clang "${CFLAGS[@]}" -I"$BL" "$BL/BootLogo.c" "$BL/BootLogoData.c" \
  "$ROOT/uefi/tests/test_bootlogo.c" -o "$OUT/test_bootlogo"
"$OUT/test_bootlogo"
clang "${CFLAGS[@]}" -I"$ROOT/openboot/src" \
  "$ROOT/openboot/src/psci.c" \
  "$ROOT/uefi/tests/test_psci.c" -o "$OUT/test_psci"
"$OUT/test_psci"
clang -std=c11 -fshort-wchar -DMDEPKG_NDEBUG -Wall -Wextra -Wno-unused-parameter -Wno-unused-function -Wno-macro-redefined -I"$ROOT/openboot/src" \
  -I"$ROOT/uefi/OpenBootPkg/Include" -I"$EDK2/MdePkg/Include" -I"$EDK2/MdePkg/Include/X64" \
  "$ROOT/openboot/src/devtopo.c" "$ROOT/openboot/src/edk2_usbpt.c" "$ROOT/openboot/src/cpuspeed.c" "${DEVTABLE[@]}" "$ROOT/openboot/src/psci.c" \
  "$ROOT/openboot/src/edid.c" "$ROOT/openboot/src/agx_ext.c" \
  "$ROOT/uefi/OpenBootPkg/Library/OpenBootPMURtcLib/OpenBootPMURtcLib.c" \
  "$ROOT/uefi/OpenBootPkg/Library/OpenBootQspiLib/OpenBootQspiLib.c" \
  "$ROOT/uefi/tests/test_aic_producer.c" -o "$OUT/test_aic_producer"
"$OUT/test_aic_producer" "$ROOT/devices/t6050/j716s/adt-min.bin"
clang "${CFLAGS[@]}" -I"$ROOT/openboot/src" \
  "$ROOT/openboot/src/edk2_handoff.c" \
  "$ROOT/openboot/src/devtopo.c" \
  "$ROOT/openboot/src/edk2_usbpt.c" \
  "$ROOT/openboot/src/cpuspeed.c" "${DEVTABLE[@]}" \
  "$ROOT/openboot/src/psci.c" \
  "$ROOT/openboot/src/edid.c" \
  "$ROOT/openboot/src/agx_ext.c" \
  "$ROOT/uefi/OpenBootPkg/Library/OpenBootPMURtcLib/OpenBootPMURtcLib.c" \
  "$ROOT/uefi/OpenBootPkg/Library/OpenBootQspiLib/OpenBootQspiLib.c" \
  "$ROOT/uefi/tests/qspi_mock.c" \
  "$ROOT/uefi/tests/test_qspi_clock.c" -o "$OUT/test_qspi_clock"
"$OUT/test_qspi_clock"
clang "${CFLAGS[@]}" -I"$ROOT/openboot/src" \
  "$ROOT/openboot/src/vgic.c" \
  "$ROOT/uefi/tests/test_vgic.c" -o "$OUT/test_vgic"
"$OUT/test_vgic"
clang "${CFLAGS[@]}" -I"$ROOT/openboot/src" \
  "$ROOT/openboot/src/vgic.c" \
  "$ROOT/uefi/tests/test_vgic_spi.c" -o "$OUT/test_vgic_spi"
"$OUT/test_vgic_spi"
clang "${CFLAGS[@]}" -I"$EDK2/MdeModulePkg/Include" \
  -DOPENBOOT_ACPI_MADT \
  "$ROOT/uefi/OpenBootPkg/Library/OpenBootHandoffLib/HandoffValidate.c" \
  "$ROOT/uefi/OpenBootPkg/Drivers/OpenBootAcpiDxe/AcpiTable.c" \
  "$ROOT/uefi/OpenBootPkg/Drivers/OpenBootAcpiDxe/Gtdt.c" \
  "$ROOT/uefi/OpenBootPkg/Drivers/OpenBootAcpiDxe/OpenBootAcpiDxe.c" \
  "$ROOT/uefi/OpenBootPkg/Drivers/OpenBootAcpiDxe/Madt.c" \
  "$ROOT/uefi/tests/test_madt.c" -o "$OUT/test_madt"
"$OUT/test_madt"
# The emulator window can be moved at build time (OPENBOOT_VGIC_GICD_BASE):
# for a hardware A/B it is put at an IPA the EL2 stage-2 leaves unmapped.
clang "${CFLAGS[@]}" -I"$EDK2/MdeModulePkg/Include" \
  -DOPENBOOT_ACPI_MADT -DOPENBOOT_VGIC_GICD_BASE=0x1F000000000ULL \
  -DEXPECT_GICD_BASE=0x1F000000000ULL -DEXPECT_GICR_BASE=0x1F000010000ULL \
  "$ROOT/uefi/OpenBootPkg/Library/OpenBootHandoffLib/HandoffValidate.c" \
  "$ROOT/uefi/OpenBootPkg/Drivers/OpenBootAcpiDxe/AcpiTable.c" \
  "$ROOT/uefi/OpenBootPkg/Drivers/OpenBootAcpiDxe/Gtdt.c" \
  "$ROOT/uefi/OpenBootPkg/Drivers/OpenBootAcpiDxe/OpenBootAcpiDxe.c" \
  "$ROOT/uefi/OpenBootPkg/Drivers/OpenBootAcpiDxe/Madt.c" \
  "$ROOT/uefi/tests/test_madt.c" -o "$OUT/test_madt_moved"
"$OUT/test_madt_moved"
# Single-vCPU publish (OPENBOOT_VGIC_SINGLE_CPU): one GICC, the boot MPIDR, one 0x20000 frame.
clang "${CFLAGS[@]}" -I"$EDK2/MdeModulePkg/Include" \
  -DOPENBOOT_ACPI_MADT -DOPENBOOT_VGIC_GICD_BASE=0x1F000000000ULL \
  -DEXPECT_GICD_BASE=0x1F000000000ULL -DEXPECT_GICR_BASE=0x1F000010000ULL \
  -DOPENBOOT_VGIC_SINGLE_CPU \
  "$ROOT/uefi/OpenBootPkg/Library/OpenBootHandoffLib/HandoffValidate.c" \
  "$ROOT/uefi/OpenBootPkg/Drivers/OpenBootAcpiDxe/AcpiTable.c" \
  "$ROOT/uefi/OpenBootPkg/Drivers/OpenBootAcpiDxe/Gtdt.c" \
  "$ROOT/uefi/OpenBootPkg/Drivers/OpenBootAcpiDxe/OpenBootAcpiDxe.c" \
  "$ROOT/uefi/OpenBootPkg/Drivers/OpenBootAcpiDxe/Madt.c" \
  "$ROOT/uefi/tests/test_madt.c" -o "$OUT/test_madt_single"
"$OUT/test_madt_single"
# All 18 cores to the guest (a boot without the debug core): 18 GICCs, cpu12..17 class 1, a 18 * 0x20000 redistributor range.
clang "${CFLAGS[@]}" -I"$EDK2/MdeModulePkg/Include" \
  -DOPENBOOT_ACPI_MADT -DSMP_CPU_COUNT=18U \
  "$ROOT/uefi/OpenBootPkg/Library/OpenBootHandoffLib/HandoffValidate.c" \
  "$ROOT/uefi/OpenBootPkg/Drivers/OpenBootAcpiDxe/AcpiTable.c" \
  "$ROOT/uefi/OpenBootPkg/Drivers/OpenBootAcpiDxe/Gtdt.c" \
  "$ROOT/uefi/OpenBootPkg/Drivers/OpenBootAcpiDxe/OpenBootAcpiDxe.c" \
  "$ROOT/uefi/OpenBootPkg/Drivers/OpenBootAcpiDxe/Madt.c" \
  "$ROOT/uefi/tests/test_madt.c" -o "$OUT/test_madt_18"
"$OUT/test_madt_18"
# Flat efficiency class (MADT_FLAT_EFF_CLASS): every GICC publishes class 0.
clang "${CFLAGS[@]}" -I"$EDK2/MdeModulePkg/Include" \
  -DOPENBOOT_ACPI_MADT -DOPENBOOT_MADT_FLAT_EFF_CLASS \
  "$ROOT/uefi/OpenBootPkg/Library/OpenBootHandoffLib/HandoffValidate.c" \
  "$ROOT/uefi/OpenBootPkg/Drivers/OpenBootAcpiDxe/AcpiTable.c" \
  "$ROOT/uefi/OpenBootPkg/Drivers/OpenBootAcpiDxe/Gtdt.c" \
  "$ROOT/uefi/OpenBootPkg/Drivers/OpenBootAcpiDxe/OpenBootAcpiDxe.c" \
  "$ROOT/uefi/OpenBootPkg/Drivers/OpenBootAcpiDxe/Madt.c" \
  "$ROOT/uefi/tests/test_madt.c" -o "$OUT/test_madt_flat"
"$OUT/test_madt_flat"
# DBG2 gating: without OPENBOOT_ACPI_DBG2 the table is absent (test_acpi
# above), with it the Samsung DBG2 must be structurally valid and the
# dockchannel console must still not produce one.
clang "${CFLAGS[@]}" -DOPENBOOT_ACPI_DBG2 \
  -I"$EDK2/MdeModulePkg/Include" \
  "$ROOT/uefi/OpenBootPkg/Library/OpenBootHandoffLib/HandoffValidate.c" \
  "$ROOT/uefi/OpenBootPkg/Drivers/OpenBootAcpiDxe/AcpiTable.c" \
  "$ROOT/uefi/OpenBootPkg/Drivers/OpenBootAcpiDxe/Gtdt.c" \
  "$ROOT/uefi/OpenBootPkg/Drivers/OpenBootAcpiDxe/OpenBootAcpiDxe.c" \
  "$ROOT/uefi/OpenBootPkg/Drivers/OpenBootAcpiDxe/AcpiDbg2.c" \
  "$ROOT/uefi/tests/test_acpi.c" -o "$OUT/test_acpi_dbg2"
"$OUT/test_acpi_dbg2"
# KD_VUART: the emulated debug UART as a standard DBG2 serial port (PL011 / SBSA, namespace "."); the Samsung subtype stays off without OPENBOOT_ACPI_DBG2
clang "${CFLAGS[@]}" -DOPENBOOT_KD_VUART \
  -I"$EDK2/MdeModulePkg/Include" \
  "$ROOT/uefi/OpenBootPkg/Library/OpenBootHandoffLib/HandoffValidate.c" \
  "$ROOT/uefi/OpenBootPkg/Drivers/OpenBootAcpiDxe/AcpiTable.c" \
  "$ROOT/uefi/OpenBootPkg/Drivers/OpenBootAcpiDxe/Gtdt.c" \
  "$ROOT/uefi/OpenBootPkg/Drivers/OpenBootAcpiDxe/OpenBootAcpiDxe.c" \
  "$ROOT/uefi/OpenBootPkg/Drivers/OpenBootAcpiDxe/AcpiDbg2.c" \
  "$ROOT/uefi/tests/test_acpi.c" -o "$OUT/test_acpi_kdvuart"
"$OUT/test_acpi_kdvuart"
clang "${CFLAGS[@]}" \
  "$ROOT/uefi/tests/test_serial_console.c" -o "$OUT/test_serial_console"
"$OUT/test_serial_console"
clang "${CFLAGS[@]}" -DOPENBOOT_CON_APPEND \
  "$ROOT/uefi/tests/test_serial_console.c" -o "$OUT/test_serial_console_dxe"
"$OUT/test_serial_console_dxe"
clang "${CFLAGS[@]}" -I"$EDK2/ArmPlatformPkg/Include" \
  "$ROOT/uefi/OpenBootPkg/Library/OpenBootHandoffLib/HandoffValidate.c" \
  "$ROOT/uefi/OpenBootPkg/Library/OpenBootHandoffLib/SecHandoff.c" \
  "$ROOT/uefi/OpenBootPkg/Library/OpenBootPlatformLib/OpenBootPlatformLib.c" \
  "$ROOT/uefi/tests/test_mmio_map.c" -o "$OUT/test_mmio_map"
"$OUT/test_mmio_map"
clang "${CFLAGS[@]}" -DNO_MSABI_VA_FUNCS -include "$ROOT/uefi/tests/debug_route_pcd_stubs.h" \
  "$ROOT/uefi/OpenBootPkg/Library/OpenBootDebugLib/OpenBootDebugLib.c" \
  "$ROOT/uefi/tests/test_debug_route.c" -o "$OUT/test_debug_route"
"$OUT/test_debug_route"
clang "${CFLAGS[@]}" -I"$EDK2/MdeModulePkg/Include" \
  "$ROOT/uefi/OpenBootPkg/Drivers/OpenBootGopDxe/OpenBootGopDxe.c" \
  "$ROOT/uefi/tests/test_gop.c" -o "$OUT/test_gop"
"$OUT/test_gop"
clang -std=c11 -Wall -Wextra -Werror -I"$ROOT/openboot/src" \
  "$ROOT/openboot/src/edid.c" \
  "$ROOT/uefi/tests/test_edid.c" -o "$OUT/test_edid"
"$OUT/test_edid"
# The trust blobs are generated from the public certificates in OB_SECUREBOOT_CERT_DIR (docs/secure-boot-certs.md); no fallback.
python3 "$ROOT/uefi/OpenBootPkg/Tools/gen_secure_boot_certs.py"
clang "${CFLAGS[@]}" -I"$EDK2/MdeModulePkg/Include" \
  "$ROOT/uefi/tests/test_secure_boot.c" -o "$OUT/test_secure_boot"
"$OUT/test_secure_boot"
# The review-gate integration test: the REAL AuthVariableLib + VariablePolicyLib
# against the production locking (SecureBootPolicy.c) and trust blobs. Crypto on
# the exercised path is real (libcrypto X.509); everything else fails closed.
SB_AV_CFLAGS=("${CFLAGS[@]}" -I"$EDK2/MdeModulePkg/Include" -I"$EDK2/SecurityPkg/Include" -I"$EDK2/CryptoPkg/Include"
  -I"$ROOT/uefi/tests")
SB_AV_INCLUDES=(-include Uefi/UefiBaseType.h -include Library/PcdLib.h
  -include secure_boot_pcd_shim.h)
SB_AV_OBJ="$OUT/sb_authvar"
mkdir -p "$SB_AV_OBJ"
for src in \
  SecurityPkg/Library/AuthVariableLib/AuthVariableLib \
  SecurityPkg/Library/AuthVariableLib/AuthService \
  MdeModulePkg/Library/VariablePolicyLib/VariablePolicyLib \
  MdeModulePkg/Library/VariablePolicyLib/VariablePolicyExtraInitNull \
  MdePkg/Library/BaseSafeIntLib/SafeIntLib \
  MdePkg/Library/BaseSafeIntLib/SafeIntLib64; do
  inc=("${SB_AV_INCLUDES[@]}")
  case "$src" in
    *VariablePolicyExtraInitNull) inc=(-include PiDxe.h -include Library/PcdLib.h -include secure_boot_pcd_shim.h) ;;
  esac
  clang "${SB_AV_CFLAGS[@]}" "${inc[@]}" -c "$EDK2/$src.c" -o "$SB_AV_OBJ/$(basename "$src").o"
done
clang "${SB_AV_CFLAGS[@]}" \
  "$ROOT/uefi/tests/test_secure_boot_authvar.c" "$SB_AV_OBJ"/*.o -lcrypto \
  -o "$OUT/test_secure_boot_authvar"
"$OUT/test_secure_boot_authvar"
bash "$ROOT/uefi/tests/test_sec_header_size.sh"
bash "$ROOT/uefi/tests/check_abi_numbers.sh"
# The AGX record builder and the GPU0/DSP0 SSDT over the real AmlLib (uefi/tests/run_agx.sh).
bash "$ROOT/uefi/tests/run_agx.sh"
bash "$ROOT/uefi/tests/check_sec_headroom.sh"
bash "$ROOT/uefi/tests/test_cpus_refusals.sh"
bash "$ROOT/uefi/tests/test_pptt_refusals.sh"
bash "$ROOT/uefi/tests/test_cppc_refusals.sh"
bash "$ROOT/uefi/tests/test_tb_refusals.sh"
if [ "${UEFI_TEST_SKIP_FD:-}" = 1 ]; then
  echo "test_firmware.py: SKIP (UEFI_TEST_SKIP_FD=1)"
else
  python3 "$ROOT/uefi/tests/test_firmware.py"
fi
