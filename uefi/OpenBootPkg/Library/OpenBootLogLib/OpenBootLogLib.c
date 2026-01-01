/** @file
  Append-only writer for the stage-1 lifeline log ring.

  The on-carveout layout is produced by openboot/src/lifeline.c and mirrored
  here (64-byte header + data ring, dashcam-style overwrite):

      u64 magic       "OBLL1DUG"
      u64 size        total carveout bytes
      u64 write_off   logical stream length (mod data size for the ring)
      u64 generation
      u32 crc32       unused by this writer
      u32 flags
      u64 time_base   wall-clock epoch at ticks_base (0 = uncalibrated)
      u64 ticks_base  CNTPCT when time_base was taken
      u64 console_row text row for the next framebuffer console line (UEFI only)
      u8  data[size - 0x40]

  Timestamps: identical scheme to stage-1.  CNTPCT/CNTFRQ are readable at any
  exception level, before and after the MMU comes up.

  SPDX-License-Identifier: GPL-2.0-or-later
  SPDX-FileCopyrightText: 2026 Sasha Kot
**/

#include <Base.h>
#include <Library/BaseLib.h>
#include <Library/PrintLib.h>
#include <Library/OpenBootLogLib.h>

#define OB_LOG_MAGIC    0x4f424c4c31445547ULL /* "OBLL1DUG" */
#define OB_LOG_HDR_SIZE 0x40

typedef struct {
  volatile UINT64  Magic;
  volatile UINT64  Size;
  volatile UINT64  WriteOff;
  volatile UINT64  Generation;
  volatile UINT32  Crc32;
  volatile UINT32  Flags;
  volatile UINT64  TimeBase;
  volatile UINT64  TicksBase;
  volatile UINT64  ConsoleRow; /* stage-1 `_pad`; data stays at offset 0x40 */
  volatile UINT8   Data[1];
} OB_LOG;

static OB_LOG  *mLog;
static UINT64  mDataSize;

static UINT64
ReadCntpct (
  VOID
  )
{
  UINT64  v;
  __asm__ volatile ("mrs %0, CNTPCT_EL0" : "=r"(v));
  return v;
}

static UINT64
ReadCntfrq (
  VOID
  )
{
  UINT64  v;
  __asm__ volatile ("mrs %0, CNTFRQ_EL0" : "=r"(v));
  return v;
}

VOID
EFIAPI
OpenBootLogInitFromHandoff (
  IN CONST OPENBOOT_UEFI_HANDOFF  *Handoff
  )
{
  OB_LOG  *h;

  mLog      = NULL;
  mDataSize = 0;
  if ((Handoff == NULL) || (Handoff->HeaderSize < 320) ||
      (Handoff->LogCarveoutBase == 0) || (Handoff->LogCarveoutSize <= OB_LOG_HDR_SIZE))
  {
    return;
  }

  h = (OB_LOG *)(UINTN)Handoff->LogCarveoutBase; /* identity-mapped VA == PA */
  if (h->Magic != OB_LOG_MAGIC) {
    return; /* stage-1 did not initialise the ring this boot */
  }

  mLog      = h;
  mDataSize = Handoff->LogCarveoutSize - OB_LOG_HDR_SIZE;
}

UINT32
EFIAPI
OpenBootLogConsoleRowGet (
  VOID
  )
{
  return (mLog == NULL) ? 0 : (UINT32)mLog->ConsoleRow;
}

VOID
EFIAPI
OpenBootLogConsoleRowSet (
  IN UINT32  Row
  )
{
  if (mLog != NULL) {
    mLog->ConsoleRow = Row;
  }
}

BOOLEAN
EFIAPI
OpenBootLogIsReady (
  VOID
  )
{
  return mLog != NULL;
}

/* Howard Hinnant's civil_from_days. */
STATIC
VOID
EpochToYmd (
  IN  UINT64  Epoch,
  OUT UINT32  *Year,
  OUT UINT32  *Month,
  OUT UINT32  *Day
  )
{
  UINT64  z    = Epoch / 86400 + 719468;
  UINT64  era  = z / 146097;
  UINT64  doe  = z - era * 146097;
  UINT64  yoe  = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
  UINT64  y    = yoe + era * 400;
  UINT64  doy  = doe - (365 * yoe + yoe / 4 - yoe / 100);
  UINT64  mp   = (5 * doy + 2) / 153;

  *Day   = (UINT32)(doy - (153 * mp + 2) / 5 + 1);
  *Month = (UINT32)(mp < 10 ? mp + 3 : mp - 9);
  *Year  = (UINT32)(y + (*Month <= 2));
}

STATIC
UINTN
FormatStamp (
  OUT CHAR8  *Stamp,
  IN  UINTN  Capacity
  )
{
  UINT64  freq = ReadCntfrq ();

  if (freq == 0) {
    return 0;
  }

  UINT64  ticks = ReadCntpct ();
  UINT64  epoch;
  UINT32  y, mo, d;
  UINTN   n = 0;

  if (mLog->TimeBase != 0) {
    epoch = mLog->TimeBase + (ticks - mLog->TicksBase) / freq;
  } else {
    epoch = ticks / freq; /* uncalibrated: print raw uptime seconds */
  }

  EpochToYmd (epoch, &y, &mo, &d);
  n = AsciiSPrint (
        Stamp,
        Capacity,
        "[%04d-%02d-%02d %02d:%02d:%02d] ",
        y,
        mo,
        d,
        (UINT32)(epoch / 3600 % 24),
        (UINT32)(epoch / 60 % 60),
        (UINT32)(epoch % 60)
        );
  if (n >= Capacity) {
    return Capacity - 1;
  }
  return n;
}

VOID
EFIAPI
OpenBootLogWrite (
  IN CONST VOID  *Buffer,
  IN UINTN       NumberOfBytes
  )
{
  CONST UINT8  *p = (CONST UINT8 *)Buffer;
  CHAR8        stamp[32];
  UINTN        stamp_len = 0;
  UINT64       off;
  UINTN        i;

  if ((mLog == NULL) || (Buffer == NULL) || (NumberOfBytes == 0)) {
    return;
  }

  if (NumberOfBytes >= 3) { /* match stage-1: no stamp on tiny fragments */
    stamp_len = FormatStamp (stamp, sizeof (stamp));
  }

  __asm__ volatile ("dmb sy" ::: "memory");
  off = mLog->WriteOff;
  for (i = 0; i < stamp_len + NumberOfBytes; i++) {
    UINT8  c = (i < stamp_len) ? (UINT8)stamp[i] : p[i - stamp_len];
    mLog->Data[off % mDataSize] = c;
    off++;
  }
  __asm__ volatile ("dmb sy" ::: "memory");
  mLog->WriteOff = off;
  __asm__ volatile ("dmb sy" ::: "memory");
}
