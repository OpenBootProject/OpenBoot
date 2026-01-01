/** @file
  Bounded Apple QSPI MC and SPI NOR operations.
  SPDX-License-Identifier: GPL-2.0-or-later
  SPDX-FileCopyrightText: 2026 Sasha Kot
**/
#ifndef OPENBOOT_QSPI_LIB_H_
#define OPENBOOT_QSPI_LIB_H_

#include <OpenBootHandoff.h>

// Register windows the library touches from ControllerPBase and ControllerCBase.
// OpenBootQspiLib.c checks its offsets fit. SEC does not map them while UEFI
// keeps off the SPI NOR (uefi/notes/volatile-variables.md).
#define OPENBOOT_QSPI_P_WINDOW_SIZE  0x1000U
#define OPENBOOT_QSPI_C_WINDOW_SIZE  0x1000U

EFI_STATUS
EFIAPI
OpenBootQspiInitialize (
  IN CONST OPENBOOT_NVSTORE_EXTENSION  *Extension
  );

EFI_STATUS
EFIAPI
OpenBootQspiRead (
  IN CONST OPENBOOT_NVSTORE_EXTENSION  *Extension,
  IN UINT32                            Address,
  OUT VOID                             *Buffer,
  IN UINTN                             Length
  );

EFI_STATUS
EFIAPI
OpenBootQspiWrite (
  IN CONST OPENBOOT_NVSTORE_EXTENSION  *Extension,
  IN UINT32                            Address,
  IN CONST VOID                        *Buffer,
  IN UINTN                             Length
  );

EFI_STATUS
EFIAPI
OpenBootQspiErase (
  IN CONST OPENBOOT_NVSTORE_EXTENSION  *Extension,
  IN UINT32                            Address
  );

EFI_STATUS
EFIAPI
OpenBootQspiEraseBlock (
  IN CONST OPENBOOT_NVSTORE_EXTENSION  *Extension,
  IN UINT32                            Address
  );

#endif
