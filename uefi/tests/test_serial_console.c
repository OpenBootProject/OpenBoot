// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../OpenBootPkg/Library/OpenBootSerialPortLib/OpenBootSerialPortLib.c"

// Panels of a few 48 px text lines, two columns. The guards on both sides of
// the framebuffer catch a draw outside it, which is a translation fault on the M5.
#define MAX_ROWS  5
#define FB_W      48
#define ROW_PX    ((size_t)CELL_H * FB_W)
#define GUARD_PX  (1u << 15)
#define SENTINEL  0x11u  // "older text": must stay where the console does not clear
#define GUARD     0xA5A5A5A5u
#define WHITE     pack_pixel10(255, 255, 255)

static OPENBOOT_UEFI_HANDOFF  handoff;
static UINT32                 *fb_mem;  // guard + framebuffer + guard
static UINT32                 *fb;
static unsigned               nrows;
static UINT32                 shared_row;

CONST OPENBOOT_UEFI_HANDOFF *EFIAPI OpenBootHandoffGet(VOID) { return &handoff; }
VOID EFIAPI OpenBootLogInitFromHandoff(IN CONST OPENBOOT_UEFI_HANDOFF *Handoff) {}
VOID EFIAPI OpenBootLogWrite(IN CONST VOID *Buffer, IN UINTN NumberOfBytes) {}
UINT32 EFIAPI OpenBootLogConsoleRowGet(VOID) { return shared_row; }
VOID EFIAPI OpenBootLogConsoleRowSet(IN UINT32 Row) { shared_row = Row; }

static void write_str(const char *s)
{
    SerialPortWrite((UINT8 *)s, strlen(s));
}

// A new framebuffer of n text rows filled with SENTINEL, and a fresh console
// state, as for an image that has just been loaded.
static void setup_fb(unsigned n)
{
    size_t i, px = n * ROW_PX;

    nrows = n;
    fb_mem = malloc((GUARD_PX + px + GUARD_PX) * sizeof(UINT32));
    assert(fb_mem != NULL);
    fb = fb_mem + GUARD_PX;
    for (i = 0; i < GUARD_PX; i++)
        fb_mem[i] = fb[px + i] = GUARD;
    for (i = 0; i < px; i++)
        fb[i] = SENTINEL;
    handoff.Flags = OPENBOOT_HANDOFF_HAS_FRAME_BUFFER;
    handoff.FrameBufferBase = (UINT64)(UINTN)fb;
    handoff.FrameBufferWidth = FB_W;
    handoff.FrameBufferHeight = n * CELL_H;
    handoff.FrameBufferStride = FB_W * 4;
    handoff.PixelFormat = PixelBitMask;
    memset(&mCon, 0, sizeof(mCon));
}

static void check_guards_and_free(void)
{
    size_t i, px = nrows * ROW_PX;

    for (i = 0; i < GUARD_PX; i++)
        assert(fb_mem[i] == GUARD && fb[px + i] == GUARD);
    free(fb_mem);
}

static const UINT32 *row_px(unsigned row)
{
    return fb + row * ROW_PX;
}

static size_t count_px(unsigned row, UINT32 value)
{
    size_t n = 0, i;

    for (i = 0; i < ROW_PX; i++)
        n += row_px(row)[i] == value;
    return n;
}

static size_t glyph_px(char ch)
{
    const UINT8 *g = &openboot_font8x16[(ch - FIRST_CH) * GLYPH_H];
    size_t n = 0;

    for (unsigned y = 0; y < GLYPH_H; y++)
        for (unsigned x = 0; x < GLYPH_W; x++)
            n += ((g[y] >> (7 - x)) & 1) * GLYPH_SC * GLYPH_SC;
    return n;
}

// The row was cleared and holds only ch's glyph (nothing for ch == 0).
static void assert_row_has(unsigned row, char ch)
{
    assert(count_px(row, WHITE) == (ch ? glyph_px(ch) : 0));
    assert(count_px(row, 0) == ROW_PX - (ch ? glyph_px(ch) : 0));
}

#ifndef OPENBOOT_CON_APPEND
static void fill_sentinel(void)
{
    for (size_t i = 0; i < nrows * ROW_PX; i++)
        fb[i] = SENTINEL;
}

// The row was never cleared: no pixel is zero (a glyph only adds WHITE).
static void assert_row_untouched(unsigned row)
{
    assert(count_px(row, 0) == 0);
}

// SEC blanks once, fills the panel top to bottom, and then wraps: the cursor
// goes back to row 0 and clears that row and the next. Rows are never moved.
static void wrap_goes_to_row_0_and_clears_two_rows(void)
{
    UINT32 snap[ROW_PX];

    setup_fb(3);
    shared_row = 7;
    SerialPortInitialize();
    assert(count_px(0, 0) == ROW_PX && count_px(2, 0) == ROW_PX);  // blanked
    assert(shared_row == 0);
    fill_sentinel();  // pretend older text

    // First pass: nothing is cleared, the lines only land on rows 0, 1, 2.
    write_str("A\nB\nC");
    assert(mCon.Cy == 2 && mCon.Cx == 1);
    assert(shared_row == 0);  // after the last row the next image starts at row 0
    for (unsigned r = 0; r < 3; r++)
        assert_row_untouched(r);

    // The cursor passes the last row: back to row 0, rows 0 and 1 cleared,
    // row 2 (the newest line) stays.
    memcpy(snap, row_px(2), sizeof(snap));
    write_str("\n");
    assert(mCon.Cy == 0 && mCon.Cx == 0);
    assert_row_has(0, 0);
    assert_row_has(1, 0);
    assert(memcmp(row_px(2), snap, sizeof(snap)) == 0);

    // The new line is drawn on the cleared row 0; the gap below it stays clear.
    write_str("D");
    assert_row_has(0, 'D');
    assert_row_has(1, 0);
    assert(memcmp(row_px(2), snap, sizeof(snap)) == 0);

    // Next line: row 1 (the gap) gets text, row 2 (oldest) is cleared as the
    // new gap, row 0 stays.
    write_str("\nE");
    assert(mCon.Cy == 1);
    assert_row_has(0, 'D');
    assert_row_has(1, 'E');
    assert_row_has(2, 0);

    // And again: row 2 gets text, row 0 becomes the gap.
    write_str("\nF");
    assert(mCon.Cy == 2);
    assert_row_has(0, 0);
    assert_row_has(1, 'E');
    assert_row_has(2, 'F');

    check_guards_and_free();
}

// A line longer than the panel is wide wraps to the next row the same way.
static void long_line_wraps_at_the_right_edge(void)
{
    setup_fb(3);
    SerialPortInitialize();
    fill_sentinel();

    write_str("ABCDEFG");  // 2 columns: AB, CD, EF, then G wraps to row 0
    assert(mCon.Cy == 0 && mCon.Cx == 1);
    assert(count_px(0, WHITE) == glyph_px('G'));
    assert_row_has(1, 0);
    assert_row_untouched(2);

    check_guards_and_free();
}

// A one-row panel has no gap row: each line replaces the last.
static void single_row_panel_replaces_the_line(void)
{
    setup_fb(1);
    SerialPortInitialize();
    fill_sentinel();

    write_str("A\nB");
    assert(mCon.Cy == 0);
    assert_row_has(0, 'B');

    check_guards_and_free();
}

// Long output (an exception dump) never leaves the framebuffer or the screen.
static void long_output_stays_inside_the_framebuffer(void)
{
    setup_fb(3);
    SerialPortInitialize();

    for (unsigned i = 0; i < 200; i++) {
        write_str("xx\r\n");
        assert(mCon.Cy < 3 && mCon.Cx == 0);
    }
    assert(mCon.Cy == 200 % 3);
    assert_row_has((mCon.Cy + 1) % 3, 0);  // the gap after the newest line

    check_guards_and_free();
}

// A panel shorter than one text line has no console; nothing is drawn.
static void panel_smaller_than_a_cell_disables_the_sink(void)
{
    setup_fb(1);
    handoff.FrameBufferHeight = CELL_H - 1;
    SerialPortInitialize();
    assert(!mCon.Ready);
    write_str("A\nB\n");
    assert(count_px(0, SENTINEL) == ROW_PX && mCon.Cy == 0);
    check_guards_and_free();
}

// SEC calls SerialPortInitialize again from the DebugLib constructor: the
// banner written in between must stay.
static void second_init_keeps_the_banner(void)
{
    UINT32 snap[3 * ROW_PX];

    setup_fb(3);
    SerialPortInitialize();
    assert(fb[0] == 0);  // SEC blanks once
    write_str("A");
    memcpy(snap, fb, sizeof(snap));
    SerialPortInitialize();
    assert(memcmp(fb, snap, sizeof(snap)) == 0 && mCon.Cx == 1 && mCon.Cy == 0);
    check_guards_and_free();
}
#else
// DXE images start on the row the log ring holds, write nothing until their
// first character, append below one another, and wrap at the bottom.
static void dxe_images_append_in_order_and_wrap(void)
{
    setup_fb(5);
    shared_row = 2;  // rows 0 and 1 hold the banner and a warning
    SerialPortInitialize();
    assert(mCon.Cy == 2 && mCon.Cx == 0);
    for (unsigned r = 0; r < 5; r++)
        assert(count_px(r, SENTINEL) == ROW_PX);  // init writes nothing

    // Image A: its line on row 2, rows 2 and 3 cleared on entry, and the
    // newline clears row 4 (the gap after the cursor row 3).
    write_str("A\n");
    assert(count_px(0, SENTINEL) == ROW_PX && count_px(1, SENTINEL) == ROW_PX);
    assert_row_has(2, 'A');
    assert_row_has(3, 0);
    assert_row_has(4, 0);
    assert(shared_row == 3 && mCon.Cy == 3);

    // Image B is a new console state over the same panel and ring: it
    // continues on row 3 and leaves A's line alone.
    memset(&mCon, 0, sizeof(mCon));
    SerialPortInitialize();
    assert(mCon.Cy == 3);
    write_str("B");
    assert_row_has(2, 'A');
    assert_row_has(3, 'B');
    assert_row_has(4, 0);
    assert(shared_row == 4);

    // B's next line is on the last row; the gap after it is row 0, the oldest.
    write_str("\nC");
    assert(count_px(0, SENTINEL) == 0);
    assert_row_has(0, 0);
    assert(count_px(1, SENTINEL) == ROW_PX);
    assert_row_has(4, 'C');
    assert(shared_row == 0);

    // Image C starts at row 0 (wrap): rows 0 and 1 cleared, A, B and C stay.
    memset(&mCon, 0, sizeof(mCon));
    SerialPortInitialize();
    write_str("D");
    assert_row_has(0, 'D');
    assert_row_has(1, 0);
    assert_row_has(2, 'A');
    assert_row_has(3, 'B');
    assert_row_has(4, 'C');
    assert(shared_row == 1);

    check_guards_and_free();
}

// A row beyond the panel (another resolution, a damaged header) starts at 0.
static void dxe_row_out_of_range_starts_at_row_0(void)
{
    setup_fb(3);
    shared_row = 99;
    SerialPortInitialize();
    assert(mCon.Cy == 0);
    write_str("A");
    assert_row_has(0, 'A');
    assert_row_has(1, 0);
    assert(count_px(2, SENTINEL) == ROW_PX);
    check_guards_and_free();
}

// A dump longer than the panel wraps inside a DXE image too.
static void dxe_long_output_wraps_inside_the_framebuffer(void)
{
    setup_fb(3);
    shared_row = 2;
    SerialPortInitialize();
    for (unsigned i = 0; i < 100; i++) {
        write_str("xx\r\n");
        assert(mCon.Cy < 3);
    }
    assert_row_has((mCon.Cy + 1) % 3, 0);
    check_guards_and_free();
}
#endif

int main(void)
{
#ifndef OPENBOOT_CON_APPEND
    wrap_goes_to_row_0_and_clears_two_rows();
    long_line_wraps_at_the_right_edge();
    single_row_panel_replaces_the_line();
    long_output_stays_inside_the_framebuffer();
    panel_smaller_than_a_cell_disables_the_sink();
    second_init_keeps_the_banner();
#else
    dxe_images_append_in_order_and_wrap();
    dxe_row_out_of_range_starts_at_row_0();
    dxe_long_output_wraps_inside_the_framebuffer();
#endif
    puts("serial console: PASS");
    return 0;
}
