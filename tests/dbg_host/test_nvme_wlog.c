// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* nvme_med_wlog.c: the write classifier by LBA class and the decoded GPT diff lines. */
#include <string.h>
#include "dbg_test.h"
#include "gpt_fixture.h"
#include "nvme_med_wlog.h"

#define NSZE 0xA8F5C29ull

static struct gpt_raw raw;
static struct gpt_view view;
static struct wlog_map map;
static const u8 obl_uniq[16] = {0x36, 0x76, 0x15, 0x66, 0xd3, 0x63, 0xc0, 0x40, 0xb6, 0x13, 0x7d, 0x47, 0x90, 0x87, 0x57, 0xf2};

static void setup(void)
{
    gfx_m5(&raw, &view, true);
    map = (struct wlog_map){&view, &raw, NSZE, GFX_WIN_FIRST, GFX_WIN_LAST, obl_uniq};
}

/* the class and slot of one LBA */
static void at(u64 lba, u8 cls, u8 slot)
{
    struct wlog_piece p[4];
    CHECK_EQ(wlog_split(&map, lba, 1, p, 4), 1);
    CHECK_EQ(p[0].cls, cls);
    CHECK_EQ(p[0].slot, slot);
}

TEST(wlog_class_boundaries)
{
    setup();
    at(0, WLC_PMBR, 0xFF);
    at(1, WLC_PGPT_H, 0xFF);
    at(2, WLC_PGPT_E, 0xFF);
    at(5, WLC_PGPT_E, 0xFF);
    at(6, WLC_APPLE, 0);
    at(0x60000FF, WLC_APPLE, 1);
    at(0x6000100, WLC_WIN, 4);
    at(0xA7798FF, WLC_WIN, 7);
    at(0xA779900, WLC_OBLLLOG, 0xFF);
    at(0xA788C00, WLC_FREE, 0xFF);
    at(0xA8F5C23, WLC_APPLE, 3);
    at(0xA8F5C24, WLC_BGPT_E, 0xFF);
    at(0xA8F5C27, WLC_BGPT_E, 0xFF);
    at(0xA8F5C28, WLC_BGPT_H, 0xFF);
    memset(&view.e[5], 0, sizeof(view.e[5]));
    at(0x6020100, WLC_WIN_GAP, 0xFF);
}

TEST(wlog_split_spans)
{
    struct wlog_piece p[4];
    setup();
    CHECK_EQ(wlog_split(&map, 0x60200FF, 2, p, 4), 2);
    CHECK_EQ(p[0].lba, 0x60200FF);
    CHECK_EQ(p[0].n, 1);
    CHECK_EQ(p[0].cls, WLC_WIN);
    CHECK_EQ(p[0].slot, 4);
    CHECK_EQ(p[1].lba, 0x6020100);
    CHECK_EQ(p[1].slot, 5);
    CHECK_EQ(wlog_split(&map, 0xA7798FF, 2, p, 4), 2);
    CHECK_EQ(p[0].slot, 7);
    CHECK_EQ(p[1].cls, WLC_OBLLLOG);
}

TEST(wlog_split_joins_a_run_and_reports_overflow)
{
    struct wlog_piece p[2];
    setup();
    CHECK_EQ(wlog_split(&map, 2, 4, p, 2), 1); /* the four primary array blocks are one run */
    CHECK_EQ(p[0].n, 4);
    CHECK_EQ(wlog_split(&map, 0, 3, p, 2), 3); /* PMBR, header, array: more than cap */
}

TEST(wlog_line_format)
{
    char out[96];
    struct wlog_piece h = {1, 1, WLC_PGPT_H, 0xFF}, w = {0x6000100, 8, WLC_WIN, 4};
    CHECK(wlog_line(out, sizeof(out), "nvme-reh:", &h, 7) > 0);
    CHECK_STR(out, "nvme-reh: w lba=0x1 n=1 class=PGPT-H seq=7");
    CHECK(wlog_line(out, sizeof(out), "nvme-wr:", &w, 8) > 0);
    CHECK_STR(out, "nvme-wr: w lba=0x6000100 n=8 class=WIN:4 seq=8");
    CHECK_EQ(wlog_line(out, 20, "nvme-wr:", &w, 8), -1);
}

static char got[8][160];
static u32 ngot;

static void collect(void *ctx, const char *line)
{
    (void)ctx;
    strncpy(got[ngot++], line, sizeof(got[0]) - 1);
}

/* the diff lines for block idx of raw against blk */
static u32 diff(u32 idx, const u8 *blk)
{
    ngot = 0;
    return wlog_gpt_diff(&raw, idx, blk, "nvme-reh:", collect, NULL);
}

TEST(wlog_diff_attr_name_first_last)
{
    u8 blk[4096];
    setup();
    memcpy(blk, raw.blk[2], 4096);
    blk[7 * 128 + 55] = 0x80;
    blk[7 * 128 + 48] = 1;
    CHECK_EQ(diff(2, blk), 1);
    CHECK_STR(got[0], "nvme-reh: gpt slot 7 field attr 0x0->0x8000000000000001");

    for (u32 i = 0; i < 20; i++)
        raw.blk[2][6 * 128 + 56 + 2 * i] = "Basic data partition"[i];
    memcpy(blk, raw.blk[2], 4096);
    memset(blk + 6 * 128 + 56, 0, 72);
    for (u32 i = 0; i < 7; i++)
        blk[6 * 128 + 56 + 2 * i] = "Windows"[i];
    blk[6 * 128 + 56 + 14] = 0xE9; /* not ASCII */
    blk[6 * 128 + 32] = 0x00;
    blk[6 * 128 + 33] = 0x12;
    blk[6 * 128 + 40] = 0xFE;
    CHECK_EQ(diff(2, blk), 3);
    CHECK_STR(got[0], "nvme-reh: gpt slot 6 field first 0x6021100->0x6021200");
    CHECK_STR(got[1], "nvme-reh: gpt slot 6 field last 0xa7398ff->0xa7398fe");
    CHECK_STR(got[2], "nvme-reh: gpt slot 6 field name Basic data partition->Windows?");
}

TEST(wlog_diff_header_tail)
{
    u8 blk[4096];
    setup();
    memset(raw.blk[1] + 512, 0xA5, 4096 - 512);
    memcpy(blk, raw.blk[1], 4096);
    memset(blk + 512, 0, 4096 - 512);
    CHECK_EQ(diff(1, blk), 1);
    CHECK_STR(got[0], "nvme-reh: gpt hdr pri field tail nonzero=3584->0");
}

TEST(wlog_diff_backup_header_and_pmbr)
{
    u8 blk[4096];
    setup();
    memcpy(blk, raw.blk[10], 4096);
    blk[32] ^= 1; /* alt */
    CHECK_EQ(diff(10, blk), 1);
    CHECK_STR(got[0], "nvme-reh: gpt hdr bak field alt 0x1->0x0");
    memcpy(blk, raw.blk[0], 4096);
    blk[450] ^= 1;
    blk[500] ^= 1;
    CHECK_EQ(diff(0, blk), 1);
    CHECK_STR(got[0], "nvme-reh: gpt pmbr changed bytes=2 first=450");
    memcpy(blk, raw.blk[0], 4096);
    CHECK_EQ(diff(0, blk), 0);
}

TEST(wlog_agg_due_2s)
{
    struct wlog_agg a = {0};
    struct wlog_piece w = {0x6000100, 8, WLC_WIN, 4};
    char out[256];
    CHECK(!wlog_agg_due(&a, 1999999));
    CHECK(wlog_agg_due(&a, 2000000));
    wlog_agg_add(&a, &w);
    wlog_agg_add(&a, &w);
    CHECK(wlog_agg_line(out, sizeof(out), "nvme-reh:", &a) > 0);
    CHECK_STR(out, "nvme-reh: agg PMBR=0/0 PGPT-H=0/0 PGPT-E=0/0 BGPT-E=0/0 BGPT-H=0/0 WIN=16/2 WIN-GAP=0/0 APPLE=0/0 OBLLLOG=0/0 FREE=0/0 dropped=0");
}

TEST(wlog_agg_idle_until_a_write_is_counted)
{
    struct wlog_agg a = {0};
    struct wlog_piece w = {0x6000100, 8, WLC_WIN, 4};
    CHECK(wlog_agg_idle(&a));
    wlog_agg_add(&a, &w);
    CHECK(!wlog_agg_idle(&a));
    wlog_agg_roll(&a, 2000000);
    CHECK(wlog_agg_idle(&a)); /* the next window starts empty again */
}

TEST(wlog_line_allowed_64_per_window)
{
    struct wlog_agg a = {0};
    for (u32 i = 0; i < 64; i++)
        CHECK(wlog_line_allowed(&a));
    CHECK(!wlog_line_allowed(&a));
    CHECK_EQ(a.dropped, 1);
    wlog_agg_roll(&a, 2000100);
    CHECK(wlog_line_allowed(&a));
    CHECK_EQ(a.dropped, 1);
}

TEST(wlog_agg_roll_ends_the_window)
{
    struct wlog_agg a = {0};
    struct wlog_piece w = {0x6000100, 8, WLC_WIN, 4};
    wlog_agg_add(&a, &w);
    CHECK(wlog_agg_due(&a, 2000000));
    wlog_agg_roll(&a, 2000000);
    CHECK(!wlog_agg_due(&a, 3999999));
    CHECK(wlog_agg_due(&a, 4000000));
    CHECK_EQ(a.blocks[WLC_WIN], 0);
    CHECK_EQ(a.writes[WLC_WIN], 0);
    CHECK(!wlog_agg_due(&a, 1000000)); /* clock stepped back */
}

TEST(wlog_split_edges)
{
    struct wlog_piece p[4];
    setup();
    CHECK_EQ(wlog_split(&map, 0xFFFFFFFFFFFFFFFFull, 2, p, 4), 5); /* wraps past 2^64 */
    CHECK_EQ(wlog_split(&map, 5, 2, p, 4), 2); /* GPT block into a non-GPT LBA */
    CHECK_EQ(p[0].cls, WLC_PGPT_E);
    CHECK_EQ(p[1].cls, WLC_APPLE);
    view.e[4].first = GFX_WIN_FIRST - 1; /* straddles the window edge: not wholly inside */
    at(0x6000100, WLC_APPLE, 4);
    map.obl_uniq = NULL;
    at(0xA779900, WLC_APPLE, 2);
    setup();
    memset(&view.e[7], 0, sizeof(view.e[7]));
    memset(&view.e[2], 0, sizeof(view.e[2]));
    CHECK_EQ(wlog_split(&map, 0xA7798FF, 2, p, 4), 2); /* leaves the window for a free LBA */
    CHECK_EQ(p[0].cls, WLC_WIN_GAP);
    CHECK_EQ(p[1].cls, WLC_FREE);
}
