/** @file
  Persistent debug-log access for the stage-1 lifeline carveout.

  The stage-1 image (openboot/src/lifeline.c) keeps a ring-buffered,
  timestamped console log at a fixed physical address and hands it to this
  firmware through the OpenBoot handoff (LogCarveoutBase/Size, ABI v2 @304).
  This library lets SEC/DXE append to the same ring so UEFI-era output
  survives a hang + reset exactly like stage-1 output does.  The carveout is
  identity-mapped via a runtime descriptor, so writes work pre- and post-MMU.

  SPDX-License-Identifier: GPL-2.0-or-later
  SPDX-FileCopyrightText: 2026 Sasha Kot
**/

#ifndef OPENBOOT_LOG_LIB_H_
#define OPENBOOT_LOG_LIB_H_

#include <OpenBootHandoff.h>

VOID
EFIAPI
OpenBootLogInitFromHandoff (
  IN CONST OPENBOOT_UEFI_HANDOFF  *Handoff
  );

BOOLEAN
EFIAPI
OpenBootLogIsReady (
  VOID
  );

VOID
EFIAPI
OpenBootLogWrite (
  IN CONST VOID  *Buffer,
  IN UINTN       NumberOfBytes
  );

/**
  Text row where the next image should start writing the framebuffer console.

  The ring header carries it so SEC and every DXE image (each has its own
  console state) append below one another.  Stage-1 zeroes it with the rest of
  the header.  Without a ring, Get returns 0 and Set does nothing.
**/
UINT32
EFIAPI
OpenBootLogConsoleRowGet (
  VOID
  );

VOID
EFIAPI
OpenBootLogConsoleRowSet (
  IN UINT32  Row
  );

#endif
