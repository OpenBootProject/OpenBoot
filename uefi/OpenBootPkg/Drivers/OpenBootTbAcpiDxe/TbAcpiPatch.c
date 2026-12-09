/** @file
  The TB SSDT from the handoff record OPENBOOT_EXT_THUNDERBOLT (EVENTS-PORTS plan A.6). Pure: bytes in, bytes out, no boot services.

  TbAcpi.asl carries sentinels (openboot/src/tbsvc/tbsvc_irq.h): Interrupt descriptors 0x0B7B0000 | port << 8 | index (TBN index 0..30, ATC index
  32..36), and the integers TBEN 0x0B7BE000 | port and "hpm-live" 0x0B7BF000 | port. TbAcpiPatch replaces each with the record's value and
  recomputes the checksum. It refuses (the table is then not installed) a missing or malformed record, a record whose port block is not the fixed
  layout, a sentinel of a port the record does not describe, and any count other than 31 TBN + 5 ATC descriptors and one TBEN and one hpm-live per
  port 2 and 3, so the table and EL2's forwarder rows cannot disagree.

  SPDX-License-Identifier: GPL-2.0-or-later
  SPDX-FileCopyrightText: 2026 Sasha Kot
**/

#include "TbAcpiDxe.h"

#define SENT_MAGIC_MASK  0xFFFF0000U
#define SENT_MAGIC       0x0B7B0000U
#define SENT_EN          0x0B7BE000U
#define SENT_HPM         0x0B7BF000U
#define TB_BASE          512U
#define TB_STRIDE        64U
#define TB_OFF_HPM       30U
#define TB_NCRS          31U
#define TB_OFF_DP        40U    // OPENBOOT_ACPI_TB_DP: the DP event line (TBIRQ_OFF_DP), resource index 31 of the TBN _CRS
#define TB_ATC_FIRST     32U
#define TB_ATC_N         5U

STATIC UINT32
Rd32 (
  IN CONST UINT8  *P
  )
{
  return (UINT32)P[0] | ((UINT32)P[1] << 8) | ((UINT32)P[2] << 16) | ((UINT32)P[3] << 24);
}

STATIC VOID
Wr32 (
  OUT UINT8   *P,
  IN  UINT32  V
  )
{
  P[0] = (UINT8)V;
  P[1] = (UINT8)(V >> 8);
  P[2] = (UINT8)(V >> 16);
  P[3] = (UINT8)(V >> 24);
}

EFI_STATUS
TbAcpiRecordCheck (
  IN CONST OPENBOOT_TB_EXTENSION  *Tb
  )
{
  UINTN  Index;

  if ((Tb == NULL) || (Tb->Header.Type != OPENBOOT_EXT_THUNDERBOLT) || (Tb->Header.Size != sizeof (OPENBOOT_TB_EXTENSION)) ||
      (Tb->Version != OPENBOOT_TB_VERSION) || (Tb->PortCount != OPENBOOT_TB_PORTS))
  {
    return EFI_UNSUPPORTED;
  }
  for (Index = 0; Index < OPENBOOT_TB_PORTS; Index++) {
    CONST OPENBOOT_TB_PORT  *P = &Tb->Port[Index];

    if (P->Port != Index + 1) {
      return EFI_UNSUPPORTED;
    }
    if ((P->Flags & OPENBOOT_TB_P_NHI_FWD) != 0) {
      if ((P->Port == 1) || ((P->Flags & (OPENBOOT_TB_P_PRESENT | OPENBOOT_TB_P_ENABLED)) != (OPENBOOT_TB_P_PRESENT | OPENBOOT_TB_P_ENABLED)) ||
          (P->IntidBase != TB_BASE + TB_STRIDE * (P->Port - 1U)) || (P->HpmIntid != P->IntidBase + TB_OFF_HPM) ||
          (P->AcioLines != 25) || (P->CpuLines != 4) || (P->DartLines != 1))
      {
        return EFI_UNSUPPORTED;
      }
#ifdef OPENBOOT_ACPI_TB_DP
      //
      // the DP line is the block's +40, or absent (DpIntid 0, no DP_EV)
      //
      if ((P->Flags & OPENBOOT_TB_P_DP_EV) != 0) {
        if (P->DpIntid != P->IntidBase + TB_OFF_DP) {
          return EFI_UNSUPPORTED;
        }
      } else if (P->DpIntid != 0) {
        return EFI_UNSUPPORTED;
      }
#endif
    } else if ((P->IntidBase != 0) || (P->HpmIntid != 0)) {
      return EFI_UNSUPPORTED;
    }
#ifdef OPENBOOT_ACPI_TB_DP
    if ((P->Port == 1) && (((P->Flags & OPENBOOT_TB_P_DP_EV) != 0) || (P->DpIntid != 0))) {
      return EFI_UNSUPPORTED;
    }
    if (((P->Flags & OPENBOOT_TB_P_NHI_FWD) == 0) && (((P->Flags & OPENBOOT_TB_P_DP_EV) != 0) || (P->DpIntid != 0))) {
      return EFI_UNSUPPORTED;
    }
#endif
  }
  //
  // port 1 is the debug link: never enabled, never forwarded
  //
  if ((Tb->Port[0].Flags & (OPENBOOT_TB_P_ENABLED | OPENBOOT_TB_P_NHI_FWD | OPENBOOT_TB_P_HPM_EV | OPENBOOT_TB_P_PCIE)) != 0) {
    return EFI_UNSUPPORTED;
  }
  return EFI_SUCCESS;
}

EFI_STATUS
TbAcpiPatch (
  IN OUT UINT8                      *Aml,
  IN     UINTN                      Size,
  IN     CONST OPENBOOT_TB_EXTENSION  *Tb,
  OUT    TBACPI_PATCH_COUNTS        *Counts OPTIONAL
  )
{
  TBACPI_PATCH_COUNTS  C;
  EFI_STATUS           Status;
  UINTN                Pass;
  UINTN                Off;
  UINT8                Sum;

  if ((Aml == NULL) || (Size < sizeof (EFI_ACPI_DESCRIPTION_HEADER))) {
    return EFI_INVALID_PARAMETER;
  }
  Status = TbAcpiRecordCheck (Tb);
  if (EFI_ERROR (Status)) {
    return Status;
  }
  //
  // pass 0 counts and checks, pass 1 writes: a refused table is left as it was
  //
  for (Pass = 0; Pass < 2; Pass++) {
    for (Off = 0; Off < sizeof C; Off++) {
      ((UINT8 *)&C)[Off] = 0;
    }
    for (Off = sizeof (EFI_ACPI_DESCRIPTION_HEADER); Off + 9 <= Size; Off++) {
      UINT32  V;
      UINT32  Port;
      UINT32  Idx;
      UINT32  New;

      //
      // Extended Interrupt Descriptor with one interrupt: 0x89, length 6, flags, count 1, the DWORD
      //
      if ((Aml[Off] == 0x89) && (Aml[Off + 1] == 0x06) && (Aml[Off + 2] == 0x00) && (Aml[Off + 4] == 0x01)) {
        V = Rd32 (Aml + Off + 5);
        if ((V & SENT_MAGIC_MASK) != SENT_MAGIC) {
          continue;
        }
        Port = (V >> 8) & 0xFFU;
        Idx  = V & 0xFFU;
        if ((Port < 2) || (Port > 3)) {
          return EFI_NOT_FOUND;
        }
        if (Idx < TB_NCRS) {
          C.Tbn[Port]++;
#ifdef OPENBOOT_ACPI_TB_DP
        } else if (Idx == TB_OFF_DP) {
          C.Dp[Port]++;
#endif
        } else if ((Idx >= TB_ATC_FIRST) && (Idx < TB_ATC_FIRST + TB_ATC_N)) {
          C.Atc[Port]++;
        } else {
          return EFI_NOT_FOUND;
        }
        //
        // a port without forwarding keeps unique lines of its own block (its TBN is hidden by TBEN 0; nothing raises them)
        //
        New = TB_BASE + TB_STRIDE * (Port - 1U) + Idx;
        if ((Tb->Port[Port - 1].Flags & OPENBOOT_TB_P_NHI_FWD) != 0) {
          New = (Idx == TB_OFF_HPM) ? Tb->Port[Port - 1].HpmIntid : Tb->Port[Port - 1].IntidBase + Idx;
#ifdef OPENBOOT_ACPI_TB_DP
          if (Idx == TB_OFF_DP) {
            New = ((Tb->Port[Port - 1].Flags & OPENBOOT_TB_P_DP_EV) != 0) ? Tb->Port[Port - 1].DpIntid : Tb->Port[Port - 1].IntidBase + TB_OFF_DP;
          }
#endif
        }
        if (Pass == 1) {
          Wr32 (Aml + Off + 5, New);
        }
        Off += 8;
        continue;
      }
      //
      // DWordConst (0x0C) of TBEN / hpm-live
      //
      if (Aml[Off] == 0x0C) {
        V = Rd32 (Aml + Off + 1);
        if (((V & 0xFFFFFFF0U) != SENT_EN) && ((V & 0xFFFFFFF0U) != SENT_HPM)) {
          continue;
        }
        Port = V & 0xFU;
        if ((Port < 2) || (Port > 3)) {
          return EFI_NOT_FOUND;
        }
        if ((V & 0xFFFFFFF0U) == SENT_EN) {
          C.En[Port]++;
          New = ((Tb->Port[Port - 1].Flags & OPENBOOT_TB_P_NHI_FWD) != 0) ? 1U : 0U;
        } else {
          C.Hpm[Port]++;
          New = ((Tb->Port[Port - 1].Flags & (OPENBOOT_TB_P_NHI_FWD | OPENBOOT_TB_P_HPM_EV)) == (OPENBOOT_TB_P_NHI_FWD | OPENBOOT_TB_P_HPM_EV)) ? 1U : 0U;
        }
        if (Pass == 1) {
          Wr32 (Aml + Off + 1, New);
        }
        Off += 4;
      }
    }
    if ((C.Tbn[2] != TB_NCRS) || (C.Tbn[3] != TB_NCRS) || (C.Atc[2] != TB_ATC_N) || (C.Atc[3] != TB_ATC_N) ||
        (C.En[2] != 1) || (C.En[3] != 1) || (C.Hpm[2] != 1) || (C.Hpm[3] != 1)
#ifdef OPENBOOT_ACPI_TB_DP
        || (C.Dp[2] != 1) || (C.Dp[3] != 1)
#endif
        )
    {
      if (Counts != NULL) {
        *Counts = C;
      }
      return EFI_NOT_FOUND;
    }
  }
  if (Counts != NULL) {
    *Counts = C;
  }
  Aml[9] = 0;
  Sum    = 0;
  for (Off = 0; Off < Size; Off++) {
    Sum = (UINT8)(Sum + Aml[Off]);
  }
  Aml[9] = (UINT8)(0U - Sum);
  return EFI_SUCCESS;
}
