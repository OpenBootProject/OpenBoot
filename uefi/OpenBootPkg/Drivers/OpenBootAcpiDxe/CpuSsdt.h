/** @file
  The shared builder of the CPUS SSDT (CpuSsdt.c): the processor device nodes, exposed so that can add _CPC and _PSD
  to the same nodes. Kept out of OpenBootAcpiDxe.h because it needs AmlLib's handle types.

  SPDX-License-Identifier: BSD-2-Clause-Patent
  SPDX-FileCopyrightText: 2026 Sasha Kot
**/

#ifndef OPENBOOT_CPU_SSDT_H_
#define OPENBOOT_CPU_SSDT_H_

#include "OpenBootAcpiDxe.h"
#include <Library/AmlLib/AmlLib.h>

#define CPUS_SSDT_MAX_CPUS  18U

//
// Stage 2: the layout of the EL2-backed CPPC register window the _CPC objects point at. These are
// copies of openboot/src/cppc_model.h (CPPC_WIN_BASE, CPPC_WIN_SIZE, CPPC_CPU_STRIDE and the CPPC_* register offsets; design-stage2-cppc.md
// S4, ruling R-C1); this DXE cannot include that header (it pulls in openboot's types.h), and uefi/tests/test_cppc_ssdt.c asserts that the
// copies are equal. Per guest CPU i a block of CPUS_CPPC_STRIDE bytes at CppcBase + CPUS_CPPC_STRIDE * i.
//
#define CPUS_CPPC_WIN_BASE      0x1F001200000ULL
#define CPUS_CPPC_WIN_SIZE      0x1000U
#define CPUS_CPPC_MAX_CPUS      18U     // CPPC_MAX_CPUS: CPUs the EL2 model serves (blocks 0x000..0x47f); offsets 0x480.. read 0, writes ignored
#define CPUS_CPPC_STRIDE        0x40U
#define CPUS_CPPC_DESIRED       0x00U   // 32 bit RW
#define CPUS_CPPC_MINIMUM       0x04U   // 32 bit RW
#define CPUS_CPPC_MAXIMUM       0x08U   // 32 bit RW
#define CPUS_CPPC_PERF_LIMITED  0x0cU   // 32 bit RW
#define CPUS_CPPC_REF_CTR       0x10U   // 64 bit RO
#define CPUS_CPPC_DEL_CTR       0x18U   // 64 bit RO
#define CPUS_CPPC_GUARANTEED    0x20U   // 32 bit RO
#define CPUS_CPPC_ENABLE        0x24U   // 32 bit RW

//
// Adds Device (C%03X) with Name (_HID, "ACPI0007") and Name (_UID, i) under Scope for every guest CPU i < Cp->CpuCount, and returns
// each device's node in Devices[i]; Devices[CpuCount..17] are set to NULL. Scope, Cp or Devices NULL, or a CpuCount of 0 or above
// 18, is EFI_INVALID_PARAMETER with Devices untouched. On a failure after the first node was added the caller deletes the tree.
//
EFI_STATUS
EFIAPI
CpusSsdtAddCpus (
  IN  AML_OBJECT_NODE_HANDLE              Scope,
  IN  CONST OPENBOOT_CPUPERF_EXTENSION    *Cp,
  OUT AML_OBJECT_NODE_HANDLE              Devices[CPUS_SSDT_MAX_CPUS]
  );

#endif
