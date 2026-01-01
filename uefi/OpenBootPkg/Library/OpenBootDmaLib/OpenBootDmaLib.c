/** @file
  T8110 DART and SART v4 DMA mappings used by native OpenBoot drivers.

  Register formulas are shared with the working OpenBoot T8110 and SARTv4
  implementations and the AppleT8110DART/AppleSART knowledge-base entries.

  SPDX-License-Identifier: GPL-2.0-or-later
  SPDX-FileCopyrightText: 2026 Sasha Kot
**/

#include <PiDxe.h>
#include <Library/BaseMemoryLib.h>
#include <Library/IoLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/OpenBootDmaLib.h>

#define DART_TTBR_OFF       0x1400
#define DART_TTBR_VALID     BIT0
#define DART_TTBR_ADDR_MASK 0x3FFFFFFCU  // bits 29:2 = table PA[41:14]
#define DART_TCR_OFF        0x1000
#define DART_TCR_ENABLE     BIT0
#define DART_TLB_CMD        0x80
#define DART_TLB_BUSY       BIT31
#define DART_TLB_FLUSH_SID  (1U << 8)
#define DART_ENABLE_STREAMS 0xC00
#define DART_PTE_VALID      BIT0
#define DART_PTE_FLAGS      (0xFFFULL << 40)
#define DART_PAGE_SIZE      SIZE_16KB
#define DART_PTE_ADDR_MASK  0x3FFFFFFC00ULL  // bits 37:10 = PA[41:14]
#define DART_MAX_L2_TABLES  5

STATIC_ASSERT (DART_TTBR_OFF + 4 * 256 <= OPENBOOT_DART_WINDOW_SIZE, "DART TTBR outside the mapped window");
STATIC_ASSERT (DART_TCR_OFF + 4 * 256 <= OPENBOOT_DART_WINDOW_SIZE, "DART TCR outside the mapped window");
STATIC_ASSERT (DART_ENABLE_STREAMS + 4 * (256 / 32) <= OPENBOOT_DART_WINDOW_SIZE, "DART stream enables outside the mapped window");
STATIC_ASSERT (DART_TLB_CMD + 4 <= OPENBOOT_DART_WINDOW_SIZE, "DART TLB command outside the mapped window");

#define SART_CONFIG(index)  (4U * (index))
#define SART_PADDR(index)   (0x60 + 4U * (index))
#define SART_SIZE(index)    (0xC0 + 4U * (index))
#define SART_ALLOW_FLAGS    0xFFU

STATIC_ASSERT (SART_SIZE (24) <= OPENBOOT_SART_WINDOW_SIZE, "SART registers outside the mapped window");

typedef struct {
  VOID    *Allocation;
  UINTN   Pages;
  UINT64  *Table;
} DART_L2;

// The state of one DART: its page-table tree. DartBase == 0 is a free slot.
typedef struct {
  UINT64   DartBase;
  BOOLEAN  Adopted;
  UINT64   *L1;
  VOID     *L1Allocation;
  UINTN    L1Pages;
  DART_L2  L2[DART_MAX_L2_TABLES];
} DART_STATE;

STATIC DART_STATE  mDart[OPENBOOT_XHCI_MAX];

STATIC
DART_STATE *
DartFind (
  IN CONST OPENBOOT_XHCI_EXTENSION  *Extension
  )
{
  UINTN  Index;

  for (Index = 0; Index < OPENBOOT_XHCI_MAX; ++Index) {
    if ((mDart[Index].DartBase != 0) && (mDart[Index].DartBase == Extension->DartBase)) {
      return &mDart[Index];
    }
  }
  return NULL;
}

STATIC
DART_STATE *
DartFindOrClaim (
  IN CONST OPENBOOT_XHCI_EXTENSION  *Extension
  )
{
  DART_STATE  *Dart;
  UINTN       Index;

  Dart = DartFind (Extension);
  if (Dart != NULL) {
    return Dart;
  }
  for (Index = 0; Index < OPENBOOT_XHCI_MAX; ++Index) {
    if (mDart[Index].DartBase == 0) {
      mDart[Index].DartBase = Extension->DartBase;
      return &mDart[Index];
    }
  }
  return NULL;
}

STATIC
UINT64
DartPte (
  IN UINT64  Physical
  )
{
  return DART_PTE_FLAGS | ((Physical >> 4) & DART_PTE_ADDR_MASK) | DART_PTE_VALID;
}

STATIC
UINT64
DartPteAddress (
  IN UINT64  Pte
  )
{
  return (Pte & DART_PTE_ADDR_MASK) << 4;
}

STATIC
VOID *
AlignedAlloc16K (
  OUT VOID   **Allocation,
  OUT UINTN  *Pages
  )
{
  UINTN  Address;

  *Pages = 8;
  *Allocation = AllocatePages (*Pages);
  if (*Allocation == NULL) {
    return NULL;
  }
  Address = (UINTN)*Allocation;
  if ((Address & (DART_PAGE_SIZE - 1)) != 0) {
    Address = (Address + DART_PAGE_SIZE) & ~(DART_PAGE_SIZE - 1);
  }
  return (VOID *)Address;
}

STATIC
VOID
AlignedFree16K (
  IN VOID  *Allocation,
  IN UINTN Pages
  )
{
  if (Allocation != NULL) {
    FreePages (Allocation, Pages);
  }
}

STATIC
EFI_STATUS
DartEnsureL1 (
  IN OUT DART_STATE                 *Dart,
  IN CONST OPENBOOT_XHCI_EXTENSION  *Extension
  )
{
  UINT32  Ttbr;

  if (Dart->L1 != NULL) {
    return EFI_SUCCESS;
  }
  // One TTBR per stream.
  Ttbr = MmioRead32 ((UINTN)(Extension->DartBase + DART_TTBR_OFF + 4 * Extension->DartSid));
  if ((Ttbr & DART_TTBR_VALID) != 0) {
    Dart->L1 = (UINT64 *)(UINTN)((UINT64)(Ttbr & DART_TTBR_ADDR_MASK) << 12);
    Dart->Adopted = TRUE;
    return EFI_SUCCESS;
  }

  Dart->L1 = AlignedAlloc16K (&Dart->L1Allocation, &Dart->L1Pages);
  if (Dart->L1 == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }
  ZeroMem (Dart->L1, DART_PAGE_SIZE);
  MmioWrite32 ((UINTN)(Extension->DartBase + DART_TTBR_OFF + 4 * Extension->DartSid),
               DART_TTBR_VALID | ((UINT32)((UINTN)Dart->L1 >> 12) & DART_TTBR_ADDR_MASK));
  MmioWrite32 ((UINTN)(Extension->DartBase + DART_TCR_OFF + 4 * Extension->DartSid),
               DART_TCR_ENABLE);
  MmioWrite32 ((UINTN)(Extension->DartBase + DART_ENABLE_STREAMS + 4 * (Extension->DartSid / 32)),
               (UINT32)1U << (Extension->DartSid % 32));
  return EFI_SUCCESS;
}

STATIC
VOID
DartInvalidate (
  IN CONST OPENBOOT_XHCI_EXTENSION  *Extension
  )
{
  UINTN  Address;

  MmioWrite32 ((UINTN)(Extension->DartBase + DART_TLB_CMD),
               DART_TLB_FLUSH_SID | Extension->DartSid);
  Address = (UINTN)(Extension->DartBase + DART_TLB_CMD);
  for (UINTN Spin = 0; Spin < 100000; ++Spin) {
    if ((MmioRead32 (Address) & DART_TLB_BUSY) == 0) {
      return;
    }
  }
}

STATIC
UINT64 *
DartGetL2 (
  IN OUT DART_STATE  *Dart,
  IN UINTN           L1Index,
  OUT EFI_STATUS     *Status
  )
{
  UINTN  Slot;

  if ((Dart->L1[L1Index] & DART_PTE_VALID) != 0) {
    return (UINT64 *)(UINTN)DartPteAddress (Dart->L1[L1Index]);
  }
  for (Slot = 0; Slot < DART_MAX_L2_TABLES; ++Slot) {
    if (Dart->L2[Slot].Table == NULL) {
      Dart->L2[Slot].Table = AlignedAlloc16K (&Dart->L2[Slot].Allocation, &Dart->L2[Slot].Pages);
      if (Dart->L2[Slot].Table == NULL) {
        *Status = EFI_OUT_OF_RESOURCES;
        return NULL;
      }
      ZeroMem (Dart->L2[Slot].Table, DART_PAGE_SIZE);
      Dart->L1[L1Index] = DartPte ((UINT64)(UINTN)Dart->L2[Slot].Table);
      return Dart->L2[Slot].Table;
    }
  }
  *Status = EFI_OUT_OF_RESOURCES;
  return NULL;
}

EFI_STATUS
EFIAPI
OpenBootDartMap (
  IN CONST OPENBOOT_XHCI_EXTENSION  *Extension,
  IN UINT64                         Iova,
  IN UINT64                         Physical,
  IN UINT64                         Length
  )
{
  EFI_STATUS  Status;
  DART_STATE  *Dart;
  UINTN      L1Index;
  UINTN      L2Index;
  UINT64     *L2;
  UINTN      Count;
  UINTN      Index;

  if ((Extension == NULL) || ((Iova & (DART_PAGE_SIZE - 1)) != 0) ||
      ((Physical & (DART_PAGE_SIZE - 1)) != 0) ||
      ((Length & (DART_PAGE_SIZE - 1)) != 0) || (Length == 0))
  {
    return EFI_INVALID_PARAMETER;
  }
  Dart = DartFindOrClaim (Extension);
  if (Dart == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }
  Status = DartEnsureL1 (Dart, Extension);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Count = (UINTN)(Length / DART_PAGE_SIZE);
  for (Index = 0; Index < Count; ++Index) {
    L1Index = (UINTN)((Iova >> 25) & 0x1FFF);
    L2Index = (UINTN)((Iova >> 14) & 0x7FF);
    if (L1Index >= 0x2000) {
      OpenBootDartUnmap (Extension, Iova - (UINT64)Index * DART_PAGE_SIZE,
                         (UINT64)Index * DART_PAGE_SIZE);
      return EFI_INVALID_PARAMETER;
    }
    L2 = DartGetL2 (Dart, L1Index, &Status);
    if (L2 == NULL) {
      OpenBootDartUnmap (Extension, Iova - (UINT64)Index * DART_PAGE_SIZE,
                         (UINT64)Index * DART_PAGE_SIZE);
      return Status;
    }
    if ((L2[L2Index] & DART_PTE_VALID) != 0) {
      OpenBootDartUnmap (Extension, Iova - (UINT64)Index * DART_PAGE_SIZE,
                         (UINT64)Index * DART_PAGE_SIZE);
      return EFI_ALREADY_STARTED;
    }
    L2[L2Index] = DartPte (Physical);
    Iova += DART_PAGE_SIZE;
    Physical += DART_PAGE_SIZE;
  }
  DartInvalidate (Extension);
  return EFI_SUCCESS;
}

VOID
EFIAPI
OpenBootDartUnmap (
  IN CONST OPENBOOT_XHCI_EXTENSION  *Extension,
  IN UINT64                         Iova,
  IN UINT64                         Length
  )
{
  DART_STATE  *Dart;
  UINTN       Count;
  UINTN       Index;
  UINTN       L1Index;
  UINTN       L2Index;
  UINT64      *L2;

  if (Extension == NULL) {
    return;
  }
  Dart = DartFind (Extension);
  if ((Dart == NULL) || (Dart->L1 == NULL) ||
      ((Iova & (DART_PAGE_SIZE - 1)) != 0) || ((Length & (DART_PAGE_SIZE - 1)) != 0))
  {
    return;
  }
  Count = (UINTN)(Length / DART_PAGE_SIZE);
  for (Index = 0; Index < Count; ++Index) {
    L1Index = (UINTN)((Iova >> 25) & 0x1FFF);
    L2Index = (UINTN)((Iova >> 14) & 0x7FF);
    if (L1Index < 0x2000 && (Dart->L1[L1Index] & DART_PTE_VALID) != 0) {
      L2 = (UINT64 *)(UINTN)DartPteAddress (Dart->L1[L1Index]);
      L2[L2Index] = 0;
    }
    Iova += DART_PAGE_SIZE;
  }
  DartInvalidate (Extension);
}

STATIC
INTN
SartFindEntry (
  IN CONST OPENBOOT_NVME_EXTENSION  *Extension,
  IN UINT64                         Physical,
  IN UINT64                         Length,
  IN BOOLEAN                        Empty
  )
{
  UINT32  Index;
  UINT32  Config;

  for (Index = 0; Index < Extension->SartEntries; ++Index) {
    Config = MmioRead32 ((UINTN)(Extension->SartBase + SART_CONFIG (Index)));
    if (Empty) {
      if (Config == 0) {
        return (INTN)Index;
      }
    } else if ((Config != 0) &&
               ((UINT64)MmioRead32 ((UINTN)(Extension->SartBase + SART_PADDR (Index))) << 12) == Physical &&
               ((UINT64)MmioRead32 ((UINTN)(Extension->SartBase + SART_SIZE (Index))) << 12) == Length)
    {
      return (INTN)Index;
    }
  }
  return -1;
}

EFI_STATUS
EFIAPI
OpenBootSartMap (
  IN CONST OPENBOOT_NVME_EXTENSION  *Extension,
  IN UINT64                         Physical,
  IN UINT64                         Length
  )
{
  INTN  Entry;

  if ((Extension == NULL) || (Extension->SartVersion != 4) ||
      ((Physical & (DART_PAGE_SIZE - 1)) != 0) ||
      ((Length & (DART_PAGE_SIZE - 1)) != 0) || (Length == 0))
  {
    return EFI_INVALID_PARAMETER;
  }
  Entry = SartFindEntry (Extension, Physical, Length, TRUE);
  if (Entry < 0) {
    return EFI_OUT_OF_RESOURCES;
  }
  MmioWrite32 ((UINTN)(Extension->SartBase + SART_PADDR (Entry)), Physical >> 12);
  MmioWrite32 ((UINTN)(Extension->SartBase + SART_SIZE (Entry)), Length >> 12);
  MmioWrite32 ((UINTN)(Extension->SartBase + SART_CONFIG (Entry)), SART_ALLOW_FLAGS);
  return EFI_SUCCESS;
}

VOID
EFIAPI
OpenBootSartUnmap (
  IN CONST OPENBOOT_NVME_EXTENSION  *Extension,
  IN UINT64                         Physical,
  IN UINT64                         Length
  )
{
  INTN  Entry;

  if (Extension == NULL) {
    return;
  }
  Entry = SartFindEntry (Extension, Physical, Length, FALSE);
  if (Entry >= 0) {
    MmioWrite32 ((UINTN)(Extension->SartBase + SART_PADDR (Entry)), 0);
    MmioWrite32 ((UINTN)(Extension->SartBase + SART_SIZE (Entry)), 0);
    MmioWrite32 ((UINTN)(Extension->SartBase + SART_CONFIG (Entry)), 0);
  }
}

BOOLEAN
EFIAPI
OpenBootDartTreeAdopted (
  IN CONST OPENBOOT_XHCI_EXTENSION  *Extension
  )
{
  DART_STATE  *Dart;

  Dart = DartFind (Extension);
  return (Dart != NULL) && Dart->Adopted;
}

VOID
EFIAPI
OpenBootDmaReset (
  IN CONST OPENBOOT_XHCI_EXTENSION  *Extension
  )
{
  DART_STATE  *Dart;
  UINTN       Index;

  Dart = DartFind (Extension);
  if (Dart == NULL) {
    return;
  }
  for (Index = 0; Index < DART_MAX_L2_TABLES; ++Index) {
    AlignedFree16K (Dart->L2[Index].Allocation, Dart->L2[Index].Pages);
  }
  AlignedFree16K (Dart->L1Allocation, Dart->L1Pages);
  ZeroMem (Dart, sizeof (*Dart));
}
