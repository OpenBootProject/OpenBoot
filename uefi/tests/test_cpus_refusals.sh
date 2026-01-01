#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# OPENBOOT_ACPI_CPUS refusals: build.sh exits 1 before any build, and the DXE source has a matching #error.
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
D="$ROOT/uefi/OpenBootPkg/Drivers/OpenBootAcpiDxe"
EDK2="${EDK2:-${EDK2_DIR:-$ROOT/uefi/edk2}}"
fail() { echo "test_cpus_refusals: FAIL: $*" >&2; exit 1; }

err=$(OPENBOOT_ACPI_MADT=1 OPENBOOT_ACPI_CPUS=1 OPENBOOT_VGIC_SINGLE_CPU=1 bash "$ROOT/uefi/build.sh" 2>&1 >/dev/null) && fail "build.sh accepted CPUS+SINGLE_CPU"
[ "$err" = "OPENBOOT_ACPI_CPUS=1 cannot be combined with OPENBOOT_VGIC_SINGLE_CPU=1 (the MADT then has one GICC)" ] || fail "build.sh text: $err"
err=$(OPENBOOT_ACPI_MADT=1 OPENBOOT_ACPI_CPUS=TRUE OPENBOOT_VGIC_SINGLE_CPU=TRUE bash "$ROOT/uefi/build.sh" 2>&1 >/dev/null) && fail "build.sh accepted TRUE forms"
case "$err" in *"cannot be combined"*) ;; *) fail "TRUE forms text: $err";; esac
err=$(OPENBOOT_ACPI_CPUS=1 bash "$ROOT/uefi/build.sh" 2>&1 >/dev/null) && fail "build.sh accepted CPUS without MADT"
case "$err" in *"needs OPENBOOT_ACPI_MADT=1"*) ;; *) fail "needs-MADT text: $err";; esac

CF=(-fsyntax-only -std=c11 -fshort-wchar -DMDEPKG_NDEBUG -Wno-macro-redefined
  -I"$ROOT/uefi/OpenBootPkg/Include" -I"$EDK2/MdePkg/Include" -I"$EDK2/MdePkg/Include/X64" -I"$EDK2/MdeModulePkg/Include")
if clang "${CF[@]}" -DOPENBOOT_ACPI_MADT -DOPENBOOT_ACPI_CPUS -DOPENBOOT_VGIC_SINGLE_CPU "$D/OpenBootAcpiDxe.c" 2>"${TMPDIR:-/tmp}/cpus_refusal.err"; then
  fail "DXE compiled with CPUS+SINGLE_CPU"
fi
grep -q 'OPENBOOT_ACPI_CPUS cannot be combined with OPENBOOT_VGIC_SINGLE_CPU' "${TMPDIR:-/tmp}/cpus_refusal.err" || fail "DXE failed for another reason"
echo "test_cpus_refusals: PASS"
