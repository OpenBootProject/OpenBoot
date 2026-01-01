#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# OPENBOOT_ACPI_CPPC refusals: build.sh exits 1 before any build without OPENBOOT_ACPI_CPUS, and the DXE source has a matching #error.
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
D="$ROOT/uefi/OpenBootPkg/Drivers/OpenBootAcpiDxe"
EDK2="${EDK2:-${EDK2_DIR:-$ROOT/uefi/edk2}}"
fail() { echo "test_cppc_refusals: FAIL: $*" >&2; exit 1; }

err=$(OPENBOOT_ACPI_MADT=1 OPENBOOT_ACPI_CPPC=1 bash "$ROOT/uefi/build.sh" 2>&1 >/dev/null) && fail "build.sh accepted CPPC without CPUS"
[ "$err" = "OPENBOOT_ACPI_CPPC=1 needs OPENBOOT_ACPI_CPUS=1" ] || fail "build.sh text: $err"
err=$(OPENBOOT_ACPI_MADT=TRUE OPENBOOT_ACPI_CPPC=TRUE bash "$ROOT/uefi/build.sh" 2>&1 >/dev/null) && fail "build.sh accepted TRUE form"
[ "$err" = "OPENBOOT_ACPI_CPPC=1 needs OPENBOOT_ACPI_CPUS=1" ] || fail "TRUE form text: $err"

CF=(-fsyntax-only -std=c11 -fshort-wchar -DMDEPKG_NDEBUG -Wno-macro-redefined
  -I"$ROOT/uefi/OpenBootPkg/Include" -I"$EDK2/MdePkg/Include" -I"$EDK2/MdePkg/Include/X64" -I"$EDK2/MdeModulePkg/Include")
ERR="${TMPDIR:-/tmp}/cppc_refusal.err"
if clang "${CF[@]}" -DOPENBOOT_ACPI_MADT -DOPENBOOT_ACPI_CPPC "$D/OpenBootAcpiDxe.c" 2>"$ERR"; then
  fail "DXE compiled with CPPC and no CPUS"
fi
grep -q 'OPENBOOT_ACPI_CPPC needs OPENBOOT_ACPI_CPUS' "$ERR" || fail "DXE failed for another reason"
# and the accepted combination compiles (syntax only)
clang "${CF[@]}" -DOPENBOOT_ACPI_MADT -DOPENBOOT_ACPI_CPUS -DOPENBOOT_ACPI_CPPC "$D/OpenBootAcpiDxe.c" 2>"$ERR" || { cat "$ERR" >&2; fail "DXE with CPUS+CPPC does not compile"; }
# labelling rules: the _OSC unknown is an explicit UNRESOLVED hook, the shim reason is stated, and no _OSC object is emitted
grep -q 'UNRESOLVED U-C9' "$D/CpuSsdt.c" || fail "CpuSsdt.c lacks the UNRESOLVED U-C9 hook for _OSC"
grep -q 'Windows has no Apple DVFS or SMC driver; exit path: stage 2' "$D/CpuSsdt.c" || fail "CpuSsdt.c lacks the shim reason"
grep -q 'AmlCodeGenMethod.*_OSC\|"_OSC"' "$D/CpuSsdt.c" && fail "CpuSsdt.c emits an _OSC object"
echo "test_cppc_refusals: PASS"
