#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# Host tests of the AGX OpenBoot pieces (E3 record and E1 SSDT). Builds only host test binaries, never an OpenBoot image.
# EDK2=/path/to/uefi/edk2 when the submodule is not initialised in this worktree.
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
EDK2="${EDK2:-$ROOT/uefi/edk2}"
OUT="${TMPDIR:-/tmp}/openboot-agx-host-tests"
mkdir -p "$OUT"
CFLAGS=(-std=c11 -fshort-wchar -DMDEPKG_NDEBUG -Wall -Wextra -Werror -Wno-macro-redefined -Wno-unused-parameter
  -I"$ROOT/uefi/OpenBootPkg/Include"
  -I"$EDK2/MdePkg/Include"
  -I"$EDK2/MdePkg/Include/X64")

# twice: the default form of agx_guest_ext_fill and the OB_DCP_FLIP form (EDK2_HANDOFF_DCP_FLIP, the flip SPI argument)
for variant in "" "-DEDK2_HANDOFF_DCP_FLIP"; do
  clang "${CFLAGS[@]}" ${variant:+"$variant"} -I"$ROOT/openboot/src" \
    "$ROOT/uefi/OpenBootPkg/Library/OpenBootHandoffLib/HandoffValidate.c" \
    "$ROOT/openboot/src/agx_ext.c" \
    "$ROOT/uefi/tests/test_agx_ext.c" -o "$OUT/test_agx_ext"
  "$OUT/test_agx_ext"
done
# E1: SsdtAgx.c over the real AmlLib and AcpiHelperLib (DynamicTablesPkg) compiled for the host, exactly as uefi/test.sh builds
# test_ssdt: amllib_host_shim.c supplies the BaseLib/BaseMemoryLib/MemoryAllocationLib symbols on libc, and the one fixed PCD AmlLib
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
  -I"$ROOT/uefi/OpenBootPkg/Drivers/OpenBootAcpiDxe" \
  "$ROOT/uefi/OpenBootPkg/Drivers/OpenBootAcpiDxe/AcpiTable.c" \
  "$ROOT/uefi/OpenBootPkg/Drivers/OpenBootAcpiDxe/SsdtAgx.c" \
  "$ROOT/uefi/tests/amllib_host_shim.c" "${AML_OBJS[@]}" \
  "$ROOT/uefi/tests/test_ssdt_agx.c" -o "$OUT/test_ssdt_agx"
"$OUT/test_ssdt_agx"
echo "run_agx: ALL PASS"
