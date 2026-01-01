// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* el2_obmedia.c: the loader of the RAM media. The unit is built into this file (utils.h is replaced by the stubs below, it only
 * reaches for CNTPCT), the stick is a table of files, the window is a heap block at the top of a 4 GiB window nobody dereferences. */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dbg_test.h"
#include "dbg/dbg_util.h"

#define UTILS_H
#define printf(...) fake_printf(__VA_ARGS__)
static u64 fake_ticks;
static u32 fake_piece_ms; /* time one read call takes */
static inline u64 get_ticks(void) { return fake_ticks; }
static u64 ticks_to_usecs(u64 ticks) { return ticks; }
static int fake_printf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

#include "../../openboot/src/el2_obmedia.c"

#define MiB (1ull << 20)
#define MAX_FILES 8
#define WIN_MIB 16

static struct {
    const char *path;
    u64 bytes;
    u64 fail_at; /* the read call at this offset or later fails (0: never) */
    u64 short_by; /* a read ending at the file's end returns this many bytes less */
} files[MAX_FILES];
static int nfiles;
static char con[4096];
static u32 lines, checkpoints, ui_ticks_n, ui_sets;
static char ui_sub[64];
static int ui_enabled;
static u64 read_calls;

static int fake_printf(const char *fmt, ...)
{
    va_list ap;
    int n;

    va_start(ap, fmt);
    n = vsnprintf(con + strlen(con), sizeof con - strlen(con), fmt, ap);
    va_end(ap);
    lines++;
    return n;
}

void main_checkpoint(void) { checkpoints++; }
static int tick_reserve; /* ui_tick starts a second reserve, as a launch from Enter or the timer would */
static int tick_rc[8], tick_rcs, ui_enabled_at_tick;
static int reserve(u64 *win_size);
void ui_tick(void)
{
    ui_ticks_n++;
    ui_enabled_at_tick = ui_enabled;
    if (tick_reserve && tick_rcs < 8) {
        u64 w;
        tick_rc[tick_rcs++] = reserve(&w);
    }
}
void ui_entry_set(int idx, int enabled, const char *sub)
{
    CHECK_EQ(idx, UIB_USB);
    ui_sets++;
    ui_enabled = enabled;
    if (sub)
        snprintf(ui_sub, sizeof ui_sub, "%s", sub);
}

static int fake_vol;
struct openboot_uefi_volume *usb_raw_boot_volume(void) { return (struct openboot_uefi_volume *)&fake_vol; }
u32 usb_raw_boot_commands(void) { return (u32)read_calls; } /* one command per read call here */

/* byte i of file f */
static u8 pattern(int f, u64 i) { return (u8)(i * 7 + i / 251 + f * 13); }

int openboot_uefi_volume_stat(struct openboot_uefi_volume *v, const char *path, uint64_t *size, int *directory)
{
    if (!strcmp(path, "/OBMEDIA")) {
        *directory = 1;
        *size = 0;
        return 0;
    }
    for (int i = 0; i < nfiles; i++)
        if (!strcmp(path, files[i].path)) {
            *directory = 0;
            *size = files[i].bytes;
            return 0;
        }
    return -1;
}

int openboot_uefi_volume_read_file(struct openboot_uefi_volume *v, const char *path, uint64_t off, void *buf, size_t n)
{
    for (int f = 0; f < nfiles; f++) {
        if (strcmp(path, files[f].path))
            continue;
        read_calls++;
        fake_ticks += (u64)fake_piece_ms * 1000;
        if (files[f].fail_at && off + n > files[f].fail_at)
            return -1;
        if (off + n > files[f].bytes)
            return -1;
        for (size_t i = 0; i < n; i++)
            ((u8 *)buf)[i] = pattern(f, off + i);
        return (int)n - (off + n == files[f].bytes ? (int)files[f].short_by : 0);
    }
    return -1;
}

static void add(const char *path, u64 bytes)
{
    files[nfiles].path = path;
    files[nfiles].bytes = bytes;
    files[nfiles].fail_at = files[nfiles].short_by = 0;
    nfiles++;
}

static u8 *win_mem;

/* a fresh boot: the files, an empty console and counters, the window at the top of a 4 GiB one */
static void reset(void)
{
    nfiles = 0;
    memset(&g_plan, 0, sizeof g_plan);
    con[0] = 0;
    lines = checkpoints = ui_ticks_n = ui_sets = 0;
    ui_sub[0] = 0;
    tick_reserve = tick_rcs = 0;
    ui_enabled = 1;
    read_calls = 0;
    fake_ticks = 0;
    fake_piece_ms = 0;
    if (!win_mem) {
        win_mem = aligned_alloc(OBM_ALIGN, WIN_MIB * MiB);
        CHECK(win_mem != NULL);
    }
    memset(win_mem, 0, WIN_MIB * MiB);
}

static int reserve(u64 *win_size)
{
    u64 top = (u64)(uintptr_t)win_mem + WIN_MIB * MiB;
    u64 base = top - OBM_GUEST_MIN - WIN_MIB * MiB;

    *win_size = top - base;
    return el2_obmedia_reserve(base, win_size);
}

static u32 count_lines_with(const char *needle)
{
    u32 n = 0;

    for (const char *p = con; (p = strstr(p, needle)); p++)
        n++;
    return n;
}

TEST(obm_load_progress_per_piece_and_rate_limited)
{
    u64 win;

    reset();
    add("/OBMEDIA/MEDIA.000", 3 * MiB + MiB / 2);
    add("/OBMEDIA/MEDIA.001", 2 * MiB);
    add("/OBMEDIA/DRIVER.IMG", MiB / 2);
    fake_piece_ms = 2000; /* 7 pieces in 14 s, a line every 5 s */
    CHECK_EQ(reserve(&win), 0);
    CHECK_EQ(read_calls, 7);
    CHECK_EQ(checkpoints, 7);
    CHECK_EQ(ui_ticks_n, 7);
    CHECK_EQ(count_lines_with("vmsc: loading "), 2);
    CHECK(strstr(con, "vmsc: loading 3/6 MiB 0 MiB/s\n") && strstr(con, "vmsc: loading 5/6 MiB 0 MiB/s\n"));
    CHECK_EQ(count_lines_with("vmsc: lun0 5MiB "), 1);
    CHECK_EQ(count_lines_with("vmsc: lun1 512KiB "), 1);
    CHECK_EQ(count_lines_with("vmsc: reserved "), 1);
    CHECK_STR(ui_sub, "Media loaded");
    CHECK_EQ(count_lines_with("vmsc: load 6MiB 14.00s 7 commands, crc 0.00s\n"), 1);
}

/* the bytes of lun0 in the window, and the CRC the loader printed */
static void check_lun0(u64 bytes, u32 expect_chunks)
{
    u64 base, size;
    u32 crc = 0;
    char want[64];
    u64 at = 0;

    CHECK(el2_obmedia_range(&base, &size));
    for (u32 c = 0; c < expect_chunks; c++) {
        for (u64 i = 0; i < files[c].bytes; i++, at++)
            if (((u8 *)(uintptr_t)base)[at] != pattern((int)c, i)) {
                CHECK(0 && "lun0 byte");
                return;
            }
    }
    CHECK_EQ(at, bytes);
    crc = dbg_crc32(0, (u8 *)(uintptr_t)base, bytes);
    snprintf(want, sizeof want, " crc=0x%x\n", crc);
    CHECK(strstr(con, want));
}

TEST(obm_load_chunk_boundary_inside_a_piece_and_short_last_piece)
{
    u64 win;

    reset();
    add("/OBMEDIA/MEDIA.000", MiB + 512); /* its last piece is 512 bytes, the next chunk follows at once */
    add("/OBMEDIA/MEDIA.001", 3 * 512);
    add("/OBMEDIA/MEDIA.002", MiB);
    add("/OBMEDIA/DRIVER.IMG", 1024);
    CHECK_EQ(reserve(&win), 0);
    CHECK_EQ(read_calls, 2 + 1 + 1 + 1);
    check_lun0(2 * MiB + 512 + 3 * 512, 3);
    CHECK_EQ(count_lines_with("vmsc: reserved "), 1);
}

TEST(obm_load_error_mid_load_reserves_nothing)
{
    u64 win;
    u64 base, size;

    reset();
    add("/OBMEDIA/MEDIA.000", 2 * MiB);
    add("/OBMEDIA/MEDIA.001", 2 * MiB);
    add("/OBMEDIA/DRIVER.IMG", 512);
    files[1].fail_at = MiB; /* the second piece of the second chunk */
    CHECK_EQ(reserve(&win), -1);
    CHECK_EQ(count_lines_with("vmsc: media refused read-error\n"), 1);
    CHECK_EQ(count_lines_with("vmsc: lun0 "), 0);
    CHECK_EQ(count_lines_with("vmsc: load "), 0);
    CHECK_EQ(count_lines_with("vmsc: reserved "), 0);
    CHECK(!el2_obmedia_range(&base, &size));
    CHECK_EQ(win, 4 * 1024 * MiB + WIN_MIB * MiB); /* the window is untouched */
}

TEST(obm_load_short_read_is_an_error)
{
    u64 win;

    reset();
    add("/OBMEDIA/MEDIA.000", MiB + 1024);
    add("/OBMEDIA/DRIVER.IMG", 512);
    files[0].short_by = 512; /* the last read returns 512 bytes less than asked */
    CHECK_EQ(reserve(&win), -1);
    CHECK_EQ(count_lines_with("vmsc: media refused read-error\n"), 1);
    CHECK_EQ(count_lines_with("vmsc: reserved "), 0);
}

TEST(obm_load_refuses_a_nested_reserve_and_keeps_the_entry_off)
{
    u64 win;

    reset();
    add("/OBMEDIA/MEDIA.000", 3 * MiB);
    add("/OBMEDIA/DRIVER.IMG", MiB / 2);
    tick_reserve = 1;
    CHECK_EQ(reserve(&win), 0);
    CHECK_EQ(read_calls, 4); /* no second load */
    CHECK_EQ(tick_rcs, 4);
    for (int i = 0; i < tick_rcs; i++)
        CHECK_EQ(tick_rc[i], -1);
    CHECK_EQ(ui_enabled_at_tick, 0); /* nothing to click while the media load */
    CHECK_EQ(ui_enabled, 1);         /* back on afterwards */
    CHECK_STR(ui_sub, "Media loaded");
    CHECK_EQ(count_lines_with("vmsc: reserved "), 1);
}

TEST(obm_load_error_turns_the_entry_back_on)
{
    u64 win;

    reset();
    add("/OBMEDIA/MEDIA.000", 3 * MiB);
    add("/OBMEDIA/DRIVER.IMG", MiB / 2);
    files[0].fail_at = MiB;
    CHECK_EQ(reserve(&win), -1);
    CHECK_EQ(ui_enabled_at_tick, 0);
    CHECK_EQ(ui_enabled, 1);
    CHECK_STR(ui_sub, "Media load failed");
    /* and a later reserve is not refused as busy */
    files[0].fail_at = 0;
    CHECK_EQ(reserve(&win), 0);
}
