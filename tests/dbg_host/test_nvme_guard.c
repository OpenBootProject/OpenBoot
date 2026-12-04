// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* nvme_med_guard.c: the per-WRITE LBA guard at its edges (64-bit arithmetic, NSID, MDTS, disabled window) and the window check, which
 * enables the window only when the disk GUID, the Apple-set digest, the required ESP and Windows GUIDs and the entries that touch the
 * window all agree with the maintainer's constants. Built as a NO_WRITE and as a write build (groups nvme_guard and nvme_guard_wr); the unit
 * is pure, so both give the same answers. */
#include <string.h>
#include "dbg_test.h"
#include "nvme_med_guard.h"
#include "gpt_fixture.h"

#define LB 4096u
#define MDTS (1024u * 1024u)

static const struct med_window W = {.first = 1000, .last = 2000, .enabled = true};

TEST(med_guard_boundaries)
{
    CHECK(!med_guard_write(&W, 1, 999, 0, LB, MDTS));            /* first - 1 */
    CHECK(med_guard_write(&W, 1, 1000, 0, LB, MDTS));            /* first */
    CHECK(med_guard_write(&W, 1, 2000, 0, LB, MDTS));            /* last, NLB 0 */
    CHECK(!med_guard_write(&W, 1, 2001, 0, LB, MDTS));           /* last + 1 */
    CHECK(!med_guard_write(&W, 1, 2000, 1, LB, MDTS));           /* last with two LBAs */
    CHECK(med_guard_write(&W, 1, 1999, 1, LB, MDTS));            /* ends exactly on last */
    CHECK(!med_guard_write(&W, 1, 1000, 1001, LB, MDTS));        /* one LBA past last */
    CHECK(!med_guard_write(&W, 2, 1000, 0, LB, MDTS));           /* NSID 2 */
    CHECK(!med_guard_write(&W, 0, 1000, 0, LB, MDTS));           /* NSID 0 */
    CHECK(!med_guard_write(&W, 0xFFFFFFFFu, 1000, 0, LB, MDTS)); /* broadcast NSID */
    struct med_window off = W;
    off.enabled = false; /* a disabled window refuses everything, edges included */
    CHECK(!med_guard_write(&off, 1, 1000, 0, LB, MDTS));
    CHECK(!med_guard_write(&off, 1, 1500, 0, LB, MDTS));
    CHECK(!med_guard_write(&off, 1, 2000, 0, LB, MDTS));
    /* a window that fills the whole MDTS: first and last LBA of a 256-LBA transfer */
    struct med_window big = {.first = 0, .last = 4095, .enabled = true};
    CHECK(med_guard_write(&big, 1, 0, 255, LB, MDTS));
    CHECK(med_guard_write(&big, 1, 3840, 255, LB, MDTS));
    CHECK(!med_guard_write(&big, 1, 3841, 255, LB, MDTS));
}

TEST(med_guard_wrap)
{
    CHECK(!med_guard_write(&W, 1, ~0ull, 1, LB, MDTS));               /* slba + nlb wraps to 0 */
    CHECK(!med_guard_write(&W, 1, ~0ull, 0, LB, MDTS));
    CHECK(!med_guard_write(&W, 1, 1000, 0xFFFFFFFFu, LB, MDTS));       /* NLB + 1 wraps in 32 bits */
    CHECK(!med_guard_write(&W, 1, 2000, 0xFFFFFFFFu, LB, MDTS));
    struct med_window wide = {.first = 0, .last = ~0ull, .enabled = true}; /* even a window of the whole 64-bit space: MDTS refuses */
    CHECK(!med_guard_write(&wide, 1, 0, 0xFFFFFFFFu, LB, MDTS));
    CHECK(!med_guard_write(&wide, 1, ~0ull, 1, LB, MDTS));
    CHECK(med_guard_write(&wide, 1, ~0ull, 0, LB, MDTS));
    /* transfer length against MDTS */
    CHECK(med_guard_write(&W, 1, 1000, 255, LB, MDTS));                /* 256 x 4096 = 1 MiB */
    CHECK(!med_guard_write(&W, 1, 1000, 256, LB, MDTS));               /* 1 MiB + 4096 */
    struct med_window w512 = {.first = 0, .last = 9999, .enabled = true};
    CHECK(med_guard_write(&w512, 1, 1000, 2047, 512, MDTS));           /* 2048 x 512 = 1 MiB */
    CHECK(!med_guard_write(&w512, 1, 1000, 2048, 512, MDTS));
    CHECK(!med_guard_write(&W, 1, 1000, 0, 0, MDTS));                  /* no LBA size, no transfer */
    CHECK(!med_guard_write(&W, 1, 1000, 0, 0xFFFFFFFFu, MDTS));
}

static struct gpt_raw R;
static struct gpt_view V;

/* the constants the maintainer would build in for the view as it is now: slots 4-7 are ESP, MSR, Windows, WinRE, all inside the window */
static void cfg_for(struct med_window_cfg *c)
{
    memset(c, 0, sizeof(*c));
    c->first = GFX_WIN_FIRST;
    c->last = GFX_WIN_LAST;
    memcpy(c->disk_guid, V.pri.disk_guid, 16);
    memcpy(c->esp, V.e[4].uniq, 16);
    memcpy(c->msr, V.e[5].uniq, 16);
    memcpy(c->win, V.e[6].uniq, 16);
    memcpy(c->winre, V.e[7].uniq, 16);
    c->apple_digest = med_apple_digest(&V, c->first, c->last, &c->apple_count);
    c->lba_bytes = LB;
}

/* a refused window carries the reason and is the all-zero disabled state, so a caller that copies it guards nothing */
static void refused(const struct med_window_cfg *c, const char *reason)
{
    struct med_window w;
    const char *why = "";
    w.enabled = true;
    CHECK_EQ(med_window_check(&V, c, &w, &why), -1);
    CHECK_STR(why, reason);
    CHECK(!w.enabled);
    CHECK_EQ(w.first, 0);
    CHECK_EQ(w.last, 0);
    CHECK(!med_guard_write(&w, 1, GFX_WIN_FIRST, 0, LB, MDTS));
}

static void accepted(const struct med_window_cfg *c)
{
    struct med_window w;
    const char *why = "unset";
    CHECK_EQ(med_window_check(&V, c, &w, &why), 0);
    CHECK(w.enabled);
    CHECK_EQ(w.first, GFX_WIN_FIRST);
    CHECK_EQ(w.last, GFX_WIN_LAST);
    CHECK_STR(why, "");
}

TEST(med_window_accepts_owner_layout)
{
    struct med_window_cfg c;
    struct med_window w;
    const char *why;
    gfx_m5(&R, &V, true);
    cfg_for(&c);
    CHECK_EQ(c.apple_count, 4);
    accepted(&c);
    med_window_check(&V, &c, &w, &why);
    CHECK(med_guard_write(&w, 1, GFX_WIN_FIRST, 0, LB, MDTS));
    CHECK(!med_guard_write(&w, 1, GFX_WIN_FIRST - 1, 0, LB, MDTS));
    CHECK(med_guard_write(&w, 1, GFX_WIN_LAST, 0, LB, MDTS));
    CHECK(!med_guard_write(&w, 1, GFX_WIN_LAST + 1, 0, LB, MDTS)); /* OBLLLOG starts there */
}

TEST(med_window_accepts_setup_fifth_winre)
{
    struct med_window_cfg c;
    gfx_m5(&R, &V, true);
    V.e[6].last = 0xA729900; /* Setup shrinks Windows and adds a WinRE of its own behind it */
    V.e[8] = V.e[7];
    memset(V.e[8].uniq, 0xC8, 16);
    V.e[8].first = 0xA729901;
    V.e[8].last = 0xA739900 - 1;
    cfg_for(&c);
    accepted(&c);
}

TEST(med_window_accepts_unset_winre_guid_when_an_entry_ends_the_window)
{
    struct med_window_cfg c;
    gfx_m5(&R, &V, true);
    memset(&V.e[5], 0, sizeof(V.e[5])); /* no MSR */
    cfg_for(&c);
    memset(c.winre, 0, 16); /* the WinRE entry is still there and ends the window */
    accepted(&c);
}

/* no WinRE GUID in the cfg and no entry ends on `last`: the window would end in free space */
TEST(med_window_refuses_last_in_free_space_without_winre_guid)
{
    struct med_window_cfg c;
    gfx_m5(&R, &V, true);
    memset(&V.e[7], 0, sizeof(V.e[7]));
    cfg_for(&c); /* winre all-zero */
    refused(&c, "last-edge");
}

TEST(med_window_refuses_digest_mismatch)
{
    struct med_window_cfg c;
    gfx_m5(&R, &V, true);
    cfg_for(&c);
    V.e[1].name[0] = 'X';
    refused(&c, "apple-digest");
    V.e[1].name[0] = 0;
    memcpy(&V.e[9], &V.e[1], sizeof(V.e[9])); /* an extra used slot outside the window */
    V.e[9].first = 0xA7A0000;
    V.e[9].last = 0xA7A00FF;
    memset(V.e[9].uniq, 0xD9, 16);
    refused(&c, "apple-digest");
}

TEST(med_window_refuses_esp_outside)
{
    struct med_window_cfg c;
    gfx_m5(&R, &V, true);
    memcpy(&V.e[9], &V.e[4], sizeof(V.e[9]));
    memset(V.e[9].uniq, 0xD9, 16);
    V.e[9].first = 0xA7A0000;
    V.e[9].last = 0xA7A00FF;
    cfg_for(&c);
    refused(&c, "esp-outside 9");
}

TEST(med_window_refuses_straddle)
{
    struct med_window_cfg c;
    gfx_m5(&R, &V, true);
    V.e[7].last = 0xA779900; /* one LBA into OBLLLOG's first LBA, past the window */
    cfg_for(&c);
    refused(&c, "straddle 7");
}

TEST(med_window_refuses_type_and_dup_guid)
{
    struct med_window_cfg c;
    gfx_m5(&R, &V, true);
    /* inside the window, a Linux entry */
    gfx_entry((u8 *)&V.e[8], GFX_LINUX, "00000000-0000-0000-0000-0000000000c8", 0xA739900, 0xA739900);
    cfg_for(&c);
    refused(&c, "type 8");
    gfx_entry((u8 *)&V.e[8], GFX_BASIC, "00000000-0000-0000-0000-0000000000b6", 0xA739900, 0xA739900); /* Windows' GUID again */
    cfg_for(&c);
    refused(&c, "dup-guid 6");
}

TEST(med_window_refuses_missing_guids)
{
    struct med_window_cfg c;
    gfx_m5(&R, &V, true);
    cfg_for(&c);
    memset(c.win, 0xEE, 16);
    refused(&c, "win-missing");
    cfg_for(&c);
    memset(c.esp, 0xEE, 16);
    refused(&c, "esp-missing");
    cfg_for(&c);
    memset(c.esp, 0, 16); /* an unset GUID never names an entry, even a used one with a zero GUID */
    memset(V.e[4].uniq, 0, 16);
    refused(&c, "esp-missing");
}

TEST(med_window_refuses_esp_dup)
{
    struct med_window_cfg c;
    gfx_m5(&R, &V, true);
    memcpy(&V.e[8], &V.e[5], sizeof(V.e[8]));
    memcpy(V.e[8].uniq, V.e[4].uniq, 16);
    V.e[8].first = V.e[8].last = 0xA739900;
    cfg_for(&c);
    refused(&c, "esp-dup");
}

TEST(med_window_refuses_disk_guid)
{
    struct med_window_cfg c;
    gfx_m5(&R, &V, true);
    cfg_for(&c);
    c.disk_guid[15] ^= 1;
    refused(&c, "disk-guid");
}

TEST(med_window_refuses_mismatch_copies)
{
    struct med_window_cfg c;
    gfx_m5(&R, &V, true);
    cfg_for(&c);
    V.match = false; /* today's disk: the backup array is not a copy of the primary */
    refused(&c, "gpt-mismatch");
}

TEST(med_window_refuses_bad_crc)
{
    struct med_window_cfg c;
    gfx_m5(&R, &V, true);
    cfg_for(&c);
    bool *flags[4] = {&V.pri_hdr_ok, &V.pri_arr_ok, &V.bak_hdr_ok, &V.bak_arr_ok};
    for (int i = 0; i < 4; i++) { /* each flag alone */
        *flags[i] = false;
        refused(&c, "gpt-crc");
        *flags[i] = true;
    }
}

/* the window is the ESP's first LBA to the WinRE's last LBA exactly; a free LBA at either end is not part of it (a gap inside is fine) */
TEST(med_window_refuses_edges_off_the_entries)
{
    struct med_window_cfg c;
    gfx_m5(&R, &V, true);
    V.e[4].first += 1; /* a free LBA before the ESP: the window starts one LBA early */
    cfg_for(&c);
    refused(&c, "esp-edge");
    gfx_m5(&R, &V, true);
    cfg_for(&c);
    c.first += 1; /* the ESP is no longer inside: its entry is Apple-set to the digest */
    refused(&c, "apple-digest");
    gfx_m5(&R, &V, true);
    V.e[7].last -= 1; /* a free LBA after WinRE: the window ends one LBA late */
    cfg_for(&c);
    refused(&c, "winre-edge");
    gfx_m5(&R, &V, true);
    cfg_for(&c);
    c.last -= 1;
    refused(&c, "apple-digest");
}

TEST(med_window_refuses_outside_usable)
{
    struct med_window_cfg c;
    gfx_m5(&R, &V, true);
    cfg_for(&c);
    V.bak.last_usable = GFX_WIN_LAST - 1;
    refused(&c, "usable");
}

TEST(med_window_cfg_empty)
{
    struct med_window_cfg c;
    gfx_m5(&R, &V, true);
    memset(&c, 0, sizeof(c));
    refused(&c, "cfg-empty");
}

TEST(med_window_diskuuid_not_gpt_guid)
{
    /* diskutil prints the GUID in text order; the entry holds the first three fields byte-swapped (recon 6.5) */
    struct med_window_cfg c;
    gfx_m5(&R, &V, true);
    memcpy(V.e[4].uniq, "\x01\x02\x03\x04\x05\x06\x07\x08", 8);
    cfg_for(&c);
    memcpy(c.esp, "\x04\x03\x02\x01\x06\x05\x08\x07", 8);
    refused(&c, "esp-missing");
}

TEST(med_window_lba_size)
{
    struct med_window_cfg c;
    gfx_m5(&R, &V, true);
    cfg_for(&c);
    c.lba_bytes = 0;
    refused(&c, "lba-size");
}
