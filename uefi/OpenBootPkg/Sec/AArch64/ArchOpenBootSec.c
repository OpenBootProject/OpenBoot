/** @file
  Based on ArmPlatformPkg/PeilessSec/AArch64/ArchPeilessSec.c from edk2.

  Copyright (c) 2011-2017, ARM Limited. All rights reserved.
  Copyright (c) 2026, Sasha Kot

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Base.h>
#include <AArch64/AArch64.h>
#include <Library/ArmLib.h>

VOID
ArchInitialize (
  VOID
  )
{
  if (ArmReadCurrentEL () == AARCH64_EL2) {
    // Route general exceptions to the running EL2 firmware, not a guest.
    ArmWriteHcr (ARM_HCR_TGE);
  }
}
