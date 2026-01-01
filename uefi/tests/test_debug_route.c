// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
// OpenBootDebugLib: warnings, errors and ASSERTs reach SerialPortWrite (the
// screen and the ring); every other level reaches only the lifeline ring.
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <Base.h>
#include <Library/DebugLib.h>
#include <Library/OpenBootLogLib.h>

CONST CHAR8 *gEfiCallerBaseName = "test";
static unsigned screen_writes, ring_writes;

UINTN EFIAPI SerialPortWrite (IN UINT8 *Buffer, IN UINTN NumberOfBytes) { screen_writes++; return NumberOfBytes; }
RETURN_STATUS EFIAPI SerialPortInitialize (VOID) { return RETURN_SUCCESS; }
VOID EFIAPI OpenBootLogWrite (IN CONST VOID *Buffer, IN UINTN NumberOfBytes) { ring_writes++; }
UINT32 EFIAPI GetDebugPrintErrorLevel (VOID) { return 0x80000046; }
UINTN EFIAPI AsciiStrLen (IN CONST CHAR8 *String) { return strlen (String); }
UINTN EFIAPI AsciiVSPrint (OUT CHAR8 *Buf, IN UINTN Size, IN CONST CHAR8 *Fmt, IN VA_LIST M)
{
  snprintf (Buf, Size, "%s", Fmt);
  return strlen (Buf);
}
UINTN EFIAPI AsciiBSPrint (OUT CHAR8 *Buf, IN UINTN Size, IN CONST CHAR8 *Fmt, IN BASE_LIST M)
{
  snprintf (Buf, Size, "%s", Fmt);
  return strlen (Buf);
}
UINTN EFIAPI AsciiSPrint (OUT CHAR8 *Buf, IN UINTN Size, IN CONST CHAR8 *Fmt, ...)
{
  snprintf (Buf, Size, "%s", Fmt);
  return strlen (Buf);
}
VOID *EFIAPI SetMem (OUT VOID *Buffer, IN UINTN Length, IN UINT8 Value) { return memset (Buffer, Value, Length); }
VOID EFIAPI CpuBreakpoint (VOID) { assert (0); }
VOID EFIAPI CpuDeadLoop (VOID) { assert (0); }

int
main (void)
{
  DebugPrint (DEBUG_INFO, "info\n");
  DebugPrint (DEBUG_LOAD, "load\n");
  DebugPrint (DEBUG_INFO | DEBUG_LOAD, "Loading driver at\n");
  assert (screen_writes == 0 && ring_writes == 3);

  DebugPrint (DEBUG_WARN, "warn\n");
  DebugPrint (DEBUG_ERROR, "error\n");
  assert (screen_writes == 2 && ring_writes == 3);

  DebugPrint (DEBUG_POOL, "pool\n");      // below the level: nowhere
  DebugPrint (DEBUG_VERBOSE, "verbose\n");
  assert (screen_writes == 2 && ring_writes == 3);

  DebugAssert ("file.c", 1, "x");
  assert (screen_writes == 3);

  puts ("OpenBoot DebugLib routing tests OK");
  return 0;
}
