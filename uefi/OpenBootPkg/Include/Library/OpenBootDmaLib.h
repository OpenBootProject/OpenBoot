/** @file
  Raw EL2 DMA backends for T8110 DART and ANS CoastGuard SART.

  SPDX-License-Identifier: GPL-2.0-or-later
  SPDX-FileCopyrightText: 2026 Sasha Kot
**/
#ifndef OPENBOOT_DMA_LIB_H_
#define OPENBOOT_DMA_LIB_H_

#include <OpenBootHandoff.h>

// The ADT has three usb-drd nodes; the library keeps one DART state per DartBase.
#define OPENBOOT_XHCI_MAX  4

// Register window the library touches from an XHCI record's DartBase (DartSid < 256).
// SEC maps it as device memory; OpenBootDmaLib.c checks its offsets fit.
#define OPENBOOT_DART_WINDOW_SIZE  0x2000U
// Register window the library touches from the NVME record's SartBase (SartEntries <= 24).
#define OPENBOOT_SART_WINDOW_SIZE  0x1000U

EFI_STATUS
EFIAPI
OpenBootDartMap (
  IN CONST OPENBOOT_XHCI_EXTENSION  *Extension,
  IN UINT64                         Iova,
  IN UINT64                         Physical,
  IN UINT64                         Length
  );

VOID
EFIAPI
OpenBootDartUnmap (
  IN CONST OPENBOOT_XHCI_EXTENSION  *Extension,
  IN UINT64                         Iova,
  IN UINT64                         Length
  );

EFI_STATUS
EFIAPI
OpenBootSartMap (
  IN CONST OPENBOOT_NVME_EXTENSION  *Extension,
  IN UINT64                         Physical,
  IN UINT64                         Length
  );

VOID
EFIAPI
OpenBootSartUnmap (
  IN CONST OPENBOOT_NVME_EXTENSION  *Extension,
  IN UINT64                         Physical,
  IN UINT64                         Length
  );

//
// TRUE when the first OpenBootDartMap on this DART found a valid TTBR for the
// stream and adopted its tree, FALSE when the library built a fresh one (and
// before the first Map).
//
BOOLEAN
EFIAPI
OpenBootDartTreeAdopted (
  IN CONST OPENBOOT_XHCI_EXTENSION  *Extension
  );

// Frees the tables of this controller's DART state only.
VOID
EFIAPI
OpenBootDmaReset (
  IN CONST OPENBOOT_XHCI_EXTENSION  *Extension
  );

#endif
