#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# OPENBOOT_ACPI_PPTT refusals: build.sh exits 1 before any build without OPENBOOT_ACPI_CPUS, and the DXE source has a matching #error.
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
D="$ROOT/uefi/OpenBootPkg/Drivers/OpenBootAcpiDxe"
EDK2="${EDK2:-${EDK2_DIR:-$ROOT/uefi/edk2}}"
fail() { echo "test_pptt_refusals: FAIL: $*" >&2; exit 1; }

err=$(OPENBOOT_ACPI_MADT=1 OPENBOOT_ACPI_PPTT=1 bash "$ROOT/uefi/build.sh" 2>&1 >/dev/null) && fail "build.sh accepted PPTT without CPUS"
[ "$err" = "OPENBOOT_ACPI_PPTT=1 needs OPENBOOT_ACPI_CPUS=1" ] || fail "build.sh text: $err"
err=$(OPENBOOT_ACPI_MADT=TRUE OPENBOOT_ACPI_PPTT=TRUE bash "$ROOT/uefi/build.sh" 2>&1 >/dev/null) && fail "build.sh accepted TRUE form"
[ "$err" = "OPENBOOT_ACPI_PPTT=1 needs OPENBOOT_ACPI_CPUS=1" ] || fail "TRUE form text: $err"

CF=(-fsyntax-only -std=c11 -fshort-wchar -DMDEPKG_NDEBUG -Wno-macro-redefined
  -I"$ROOT/uefi/OpenBootPkg/Include" -I"$EDK2/MdePkg/Include" -I"$EDK2/MdePkg/Include/X64" -I"$EDK2/MdeModulePkg/Include")
ERR="${TMPDIR:-/tmp}/pptt_refusal.err"
if clang "${CF[@]}" -DOPENBOOT_ACPI_MADT -DOPENBOOT_ACPI_PPTT "$D/OpenBootAcpiDxe.c" 2>"$ERR"; then
  fail "DXE compiled with PPTT and no CPUS"
fi
grep -q 'OPENBOOT_ACPI_PPTT needs OPENBOOT_ACPI_CPUS' "$ERR" || fail "DXE failed for another reason"
# and the accepted combination compiles (syntax only)
clang "${CF[@]}" -DOPENBOOT_ACPI_MADT -DOPENBOOT_ACPI_CPUS -DOPENBOOT_ACPI_PPTT "$D/OpenBootAcpiDxe.c" 2>"$ERR" || { cat "$ERR" >&2; fail "DXE with CPUS+PPTT does not compile"; }
# labelling rule: the ADT cluster-id == Aff1 relation is INFERRED, never stated as a proven fact
grep -q 'cluster-id == MPIDR Aff1 is INFERRED' "$D/Pptt.c" || fail "Pptt.c lacks the INFERRED label for cluster-id == Aff1"
grep -q 'equals MPIDR Aff1' "$D/Pptt.c" && fail "Pptt.c states cluster-id equals Aff1 as a fact"
echo "test_pptt_refusals: PASS"
