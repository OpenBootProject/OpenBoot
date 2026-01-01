/** @file
  The PMU system registers the M5 cores do not implement, and what a read of one
  returns. One table for the EL1 exception handler (OpenBootPmuEmuDxe) and the
  EL2 trap of the EL1 guest (openboot/src/el2_guest_cfg.c).

  SPDX-License-Identifier: GPL-2.0-or-later
  SPDX-FileCopyrightText: 2026 Sasha Kot
**/

#ifndef OPENBOOT_PMU_EMU_H_
#define OPENBOOT_PMU_EMU_H_

#ifdef OPENBOOT_PMU_EMU_STANDALONE
#include <stdbool.h>
#include <stdint.h>
typedef uint64_t UINT64;
typedef uint32_t UINT32;
typedef bool BOOLEAN;
#define STATIC  static
#define IN
#define TRUE   true
#define FALSE  false
#else
#include <Uefi/UefiBaseType.h>
#endif

/**
  @retval TRUE   The encoding is a PMU register. Only op0 3 is: op0 2 is the debug registers.
**/
STATIC
inline
BOOLEAN
OpenBootPmuIsPmuRegister (
  IN UINT32  Op0,
  IN UINT32  Op1,
  IN UINT32  Crn,
  IN UINT32  Crm,
  IN UINT32  Op2
  )
{
  if (Op0 != 3) {
    return FALSE;
  }

  if ((Op1 == 3) && (Crn == 9) && (Crm >= 12) && (Crm <= 14)) {
    return TRUE;
  }

  if ((Op1 == 0) && (Crn == 9) && (Crm == 14) && ((Op2 == 1) || (Op2 == 2) || (Op2 == 6))) {
    return TRUE;
  }

  // PMEVCNTRn_EL0, PMEVTYPERn_EL0, PMCCFILTR_EL0
  return (Op1 == 3) && (Crn == 14) && (Crm >= 8);
}

/**
  @param[in]  CntPct  CNTPCT_EL0, the value PMCCNTR_EL0 reads as.

  @return  What a read of a PMU register returns: CntPct for PMCCNTR_EL0, LC|LP for PMCR_EL0 (N is 0:
           no event counters), 0 for the rest.
**/
STATIC
inline
UINT64
OpenBootPmuReadValue (
  IN UINT32  Op1,
  IN UINT32  Crn,
  IN UINT32  Crm,
  IN UINT32  Op2,
  IN UINT64  CntPct
  )
{
  if ((Op1 == 3) && (Crn == 9) && (Crm == 13) && (Op2 == 0)) {
    return CntPct;
  }

  // PMCR_EL0: LC (bit 6) and LP (bit 7), as the PMUs Windows runs on report them.
  return ((Op1 == 3) && (Crn == 9) && (Crm == 12) && (Op2 == 0)) ? 0xC0 : 0;
}

#endif
