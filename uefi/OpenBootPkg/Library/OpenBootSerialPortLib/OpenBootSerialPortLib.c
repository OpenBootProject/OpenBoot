/** @file
  Framebuffer text-console SerialPortLib for bring-up on the M5 (T6050).

  The internal panel is a 30-bit x2r10g10b10 framebuffer; the stage-1 launch
  marks PixelFormat = PixelBitMask so the debug stream is rendered directly as
  white text over whatever the framebuffer already shows.  There is no UART
  dependency, so SEC/DXE DEBUG output is visible on the laptop panel from the
  very first instruction after handoff validation.

  SPDX-License-Identifier: GPL-2.0-or-later
  SPDX-FileCopyrightText: 2026 Sasha Kot
**/

#include <Base.h>
#include <Library/BaseLib.h>
#include <Library/OpenBootHandoffLib.h>
#include <Library/OpenBootLogLib.h>
#include <Library/PcdLib.h>
#include <Library/SerialPortLib.h>
#include <Protocol/GraphicsOutput.h>

#include "font8x16.h"

#define GLYPH_W   8
#define GLYPH_H   16
#define GLYPH_SC  3   /* 24 px glyphs: readable on the 3456 px panel */
#define FIRST_CH 32
#define LAST_CH  126

/*
 * 30-bit packed pixel, B in the low bits (matches the stage-1 UI packing):
 *   out = (B << 2) | (G << 12) | (R << 22)
 */
static UINT32
pack_pixel10 (
  UINT8 r,
  UINT8 g,
  UINT8 b
  )
{
  return ((UINT32)b << 2) | ((UINT32)g << 12) | ((UINT32)r << 22);
}

static struct {
  volatile UINT32  *Fb;
  UINT64           StridePx;
  UINT32           Width;
  UINT32           Height;
  UINT32           Cx;
  UINT32           Cy;
  BOOLEAN          Pack10;
  BOOLEAN          Ready;
  BOOLEAN          Stale;    // rows may hold older text, so a row is cleared before it is written
  BOOLEAN          Pending;  // DXE: Cy is the start row and has not been entered yet
} mCon;

#define CELL_H  (GLYPH_H * GLYPH_SC)  // one text line, in pixel rows

RETURN_STATUS
EFIAPI
SerialPortInitialize (
  VOID
  )
{
  CONST OPENBOOT_UEFI_HANDOFF  *Handoff;
  UINT32                       rows;

  /* Once per image: SEC calls this again from the DebugLib constructor, after
   * the banner, and a second blank would erase it. */
  if (mCon.Ready) {
    return RETURN_SUCCESS;
  }

  Handoff = OpenBootHandoffGet ();
  if (Handoff != NULL) {
    /* Persistent log: SEC/DXE debug output also lands in the stage-1 ring. */
    OpenBootLogInitFromHandoff (Handoff);
  }
  if ((Handoff == NULL) ||
      ((Handoff->Flags & OPENBOOT_HANDOFF_HAS_FRAME_BUFFER) == 0) ||
      (Handoff->FrameBufferBase == 0) ||
      (Handoff->FrameBufferWidth == 0) ||
      (Handoff->FrameBufferHeight == 0) ||
      (Handoff->FrameBufferStride == 0))
  {
    return RETURN_SUCCESS; /* sink stays disabled */
  }

  mCon.Fb       = (volatile UINT32 *)(UINTN)Handoff->FrameBufferBase;
  mCon.StridePx = Handoff->FrameBufferStride / 4;
  mCon.Width    = Handoff->FrameBufferWidth;
  mCon.Height   = Handoff->FrameBufferHeight;
  mCon.Cx       = 0;
  mCon.Cy       = 0;
  mCon.Pack10   = (Handoff->PixelFormat == PixelBitMask);
  mCon.Stale    = FALSE;
  mCon.Pending  = FALSE;

  rows = mCon.Height / CELL_H;
  if ((rows == 0) || ((mCon.Width / (GLYPH_W * GLYPH_SC)) == 0)) {
    return RETURN_SUCCESS; /* panel smaller than one cell: sink stays disabled */
  }

  mCon.Ready = TRUE;

#ifdef OPENBOOT_CON_APPEND
  /* DXE: the text row is shared through the log ring (every image has its own
   * mCon). Continue on the row after the last line any earlier image or SEC
   * wrote, so the banner and other images' warnings stay on screen in order.
   * The panel is not touched until the first character: most images never
   * print. */
  mCon.Cy      = OpenBootLogConsoleRowGet ();
  if (mCon.Cy >= rows) {
    mCon.Cy = 0;
  }
  mCon.Stale   = TRUE;
  mCon.Pending = TRUE;
  return RETURN_SUCCESS;
#endif

  /* SEC: blank the panel once so the console starts clean. */
  {
    UINT64  npix = (UINT64)mCon.Height * mCon.StridePx;
    UINT64  i;

    for (i = 0; i < npix; i++) {
      mCon.Fb[i] = 0;
    }
  }
  OpenBootLogConsoleRowSet (0);
  return RETURN_SUCCESS;
}

// Plain 32-bit stores, never a read: the panel memory is slow to read and the
// SEC blank above is the proven way to write it.
static void
con_clear_row (
  UINT32  row
  )
{
  volatile UINT32  *p   = mCon.Fb + (UINT64)row * CELL_H * mCon.StridePx;
  volatile UINT32  *end = p + (UINT64)CELL_H * mCon.StridePx;

  while (p < end) {
    *p++ = 0;
  }
}

// The cursor is on row Cy. The console wraps instead of scrolling: once rows
// are stale, the row being entered and the one after it are cleared, so the
// newest line is always followed by a blank row. A row entered by a plain
// newline is already blank (it was the previous row's gap), unless nothing
// guarantees that: the first wrap, a DXE start, or a single-row panel.
static void
con_enter_row (
  UINT32   rows,
  BOOLEAN  clear_self
  )
{
  if (!mCon.Stale) {
    return;
  }

  if (clear_self || (rows < 2)) {
    con_clear_row (mCon.Cy);
  }

  if (rows >= 2) {
    con_clear_row ((mCon.Cy + 1) % rows);
  }
}

static void
con_newline (VOID)
{
  UINT32   rows = mCon.Height / CELL_H;
  BOOLEAN  first_wrap = FALSE;

  mCon.Cx = 0;
  mCon.Cy++;
  if (mCon.Cy >= rows) {
    mCon.Cy    = 0;
    first_wrap = !mCon.Stale;
    mCon.Stale = TRUE;
  }

  con_enter_row (rows, first_wrap);
}

static void
con_putc (char ch)
{
  UINT32       cols = mCon.Width / (GLYPH_W * GLYPH_SC);
  UINT32       rows = mCon.Height / CELL_H;
  UINT32       ox, oy, x, y;
  const UINT8  *glyph;

  if (!mCon.Ready) {
    return;
  }

  if (ch == '\r') {
    mCon.Cx = 0;
    return;
  }

  if (mCon.Pending) {
    mCon.Pending = FALSE;
    con_enter_row (rows, TRUE);
  }

  if (ch == '\n') {
    con_newline ();
  } else {
    if ((ch < FIRST_CH) || (ch > LAST_CH)) {
      ch = '?';
    }

    if (mCon.Cx >= cols) {
      con_newline ();
    }

    if (mCon.Cx == 0) {
      // First glyph of this line: the next image continues below it.
      OpenBootLogConsoleRowSet ((mCon.Cy + 1) % rows);
    }

    glyph = &openboot_font8x16[((UINT32)ch - FIRST_CH) * GLYPH_H];
    ox    = mCon.Cx * (GLYPH_W * GLYPH_SC);
    oy    = mCon.Cy * (GLYPH_H * GLYPH_SC);
    for (y = 0; y < GLYPH_H; y++) {
      UINT8  bits = glyph[y];
      for (x = 0; x < GLYPH_W; x++) {
        if (bits & (0x80u >> x)) {
          UINT32           dy, dx;
          volatile UINT32  *base = mCon.Fb + oy * mCon.StridePx + ox;
          for (dy = 0; dy < GLYPH_SC; dy++) {
            for (dx = 0; dx < GLYPH_SC; dx++) {
              volatile UINT32 *o = base + (y * GLYPH_SC + dy) * mCon.StridePx + x * GLYPH_SC + dx;
              *o = mCon.Pack10 ? pack_pixel10 (255, 255, 255) : 0x00FFFFFFu;
            }
          }
        }
      }
    }

    mCon.Cx++;
  }
}

UINTN
EFIAPI
SerialPortWrite (
  IN UINT8  *Buffer,
  IN UINTN  NumberOfBytes
  )
{
  UINTN  i;

  if (!mCon.Ready) {
    SerialPortInitialize ();
  }

  // The ring is the channel: a slow or faulting FB render must not hold the line back.
  OpenBootLogWrite (Buffer, NumberOfBytes);

  for (i = 0; i < NumberOfBytes; i++) {
    con_putc ((char)Buffer[i]);
  }

  return NumberOfBytes;
}

UINTN
SerialPortWriteCritical (
  IN UINT8  *Buffer,
  IN UINTN  NumberOfBytes
  )
{
  return SerialPortWrite (Buffer, NumberOfBytes);
}

UINTN
EFIAPI
SerialPortRead (
  OUT UINT8  *Buffer,
  IN  UINTN  NumberOfBytes
  )
{
  return 0;
}

BOOLEAN
EFIAPI
SerialPortPoll (
  VOID
  )
{
  return FALSE;
}

UINTN
EFIAPI
SerialPortFlush (
  VOID
  )
{
  return 0;
}

RETURN_STATUS
EFIAPI
SerialPortGetControl (
  OUT UINT32  *Control
  )
{
  *Control = 0;
  return RETURN_UNSUPPORTED;
}

RETURN_STATUS
EFIAPI
SerialPortSetAttributes (
  IN OUT UINT64              *BaudRate,
  IN OUT UINT32              *ReceiveFifoDepth,
  IN OUT UINT32              *Timeout,
  IN OUT EFI_PARITY_TYPE     *Parity,
  IN OUT UINT8               *DataBits,
  IN OUT EFI_STOP_BITS_TYPE  *StopBits
  )
{
  return RETURN_UNSUPPORTED;
}
