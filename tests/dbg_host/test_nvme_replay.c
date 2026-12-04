// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* The G2a print of the synthetic owner disk, replayed: the exact GPT bytes the S1 read must derive the window of the fixture install slot
 * (tests/fixtures/mk_owner_slot.py), and the R1 write traces on it must leave a disk that still derives it. */
#include <stdio.h>
#include <string.h>
#include "dbg_test.h"
#include "nvme_med_guard.h"
#include "gpt_fixture.h"
#include "r1_replay.h"
#include "owner_slot.h"

#define NSZE OWNER_FX_NSZE

static struct gpt_view v;
static struct obslot_view slot;

static void owner_chk(struct r1_window_chk *c)
{
    memset(c, 0, sizeof *c);
    c->slot = &slot;
    c->geo = (struct nvme_geom){.nsze = NSZE, .lba_bytes = 4096, .nn = 1, .nsid = 1};
    memcpy(c->geo.nguid, slot.nguid, 16);
    memcpy(c->geo.eui64, slot.eui64, 8);
    memcpy(c->vgid, slot.vgid, 16);
}

/* the fixture GPT as the S1 read it; slots 0-7: ISC, APFS, ESP, MSR, Windows, WinRE, log volume, Recovery */
static void load_fixture(void)
{
    static struct gpt_raw r;
    static u8 scratch[16384 + 4096];
    FILE *f = fopen("fixtures/j716s_gpt_raw.bin", "rb");

    CHECK(f && fread(&r, 1, sizeof(r), f) == sizeof(r));
    if (f)
        fclose(f);
    CHECK_EQ(gpt_read(gfx_rd, &r, 4096, NSZE, &v, scratch, sizeof(scratch)), 0);
    CHECK(v.match);
    CHECK(owner_slot_load(&slot));
}

static int derive(struct med_window *w, struct med_window *w2, u8 *esp, const char **why)
{
    struct r1_window_chk c;

    owner_chk(&c);
    return derive_window(&slot, &v, &c.geo, c.vgid, w, w2, esp, why);
}

TEST(replay_window_derives_from_the_fixture_slot)
{
    struct med_window w, w2;
    const char *why;
    u8 esp[16];
    static const u8 want_esp[16] = OWNER_FX_ESP_GUID;
    const u32 apple[4] = {0, 1, 6, 7};

    load_fixture();
    CHECK_EQ(derive(&w, &w2, esp, &why), 0);
    CHECK_STR(why, "");
    CHECK_EQ(w.first, OWNER_FX_AREA_FIRST);
    CHECK_EQ(w.last, OWNER_FX_AREA_LAST);
    CHECK_EQ(w.first, slot.area_first);
    CHECK_EQ(w.last, slot.area_last);
    CHECK(w2.enabled);
    CHECK_EQ(w2.first, OWNER_FX_LOG_FIRST);
    CHECK_EQ(w2.last, OWNER_FX_LOG_LAST);
    CHECK_MEM(esp, want_esp, 16); /* the ESP is read from the live GPT: the slot does not name it */
    for (u32 i = 0; i < 4; i++) /* by LBA: none of the Apple entries touches [first, last] */
        CHECK(v.e[apple[i]].last < w.first || v.e[apple[i]].first > w.last);
}

/* an area one LBA into the APFS entry in front of it is not Windows' area: no window */
TEST(replay_window_refuses_area_reaching_into_an_apple_entry)
{
    struct med_window w, w2;
    const char *why;

    load_fixture();
    slot.area_first -= 1;
    CHECK_EQ(derive(&w, &w2, NULL, &why), -1);
    CHECK(!w.enabled && !w2.enabled);
}

/* an entry of another type inside the area is not Windows': no window. An ESP entry retyped as Basic Data leaves no ESP to boot from. */
TEST(replay_window_refuses_wrong_type_inside_the_area)
{
    struct med_window w, w2;
    const char *why;
    u8 esp[16], zero[16] = {0}, linux_type[16], basic[16];

    load_fixture();
    memcpy(basic, v.e[4].type, 16);
    memcpy(v.e[2].type, basic, 16);
    CHECK_EQ(derive(&w, &w2, esp, &why), 0);
    CHECK_MEM(esp, zero, 16);
    memcpy(linux_type, (const u8[16]){0xaf, 0x3d, 0xc6, 0x0f, 0x83, 0x84, 0x72, 0x47, 0x8e, 0x79, 0x3d, 0x69, 0xd8, 0x47, 0x7d, 0xe4}, 16);
    memcpy(v.e[4].type, linux_type, 16);
    CHECK_EQ(derive(&w, &w2, esp, &why), -1);
    CHECK_STR(why, "type");
    CHECK(!w.enabled);
}

/* An R1 trace made from the maintainer's real GPT: Setup writes the two tables with one entry changed, as the rehearsal log would extract them
 * (r1_gpt_writes.bin records and r1_order.txt lines). slot, attr_off: the 128-byte entry that is changed and the byte of it; flush_at: after how
 * many block writes a FLUSH is logged (0: none). */
static struct r1_result replay_with_change(u32 ent, u32 attr_off, int flush_at, bool with_cfg)
{
    static struct gpt_raw s1, t;
    static u8 recs[11 * R1_REC_BYTES];
    static char order[512];
    const u32 seq_order[11] = {2, 3, 4, 5, 1, 6, 7, 8, 9, 10, 0}; /* the primary array, its header, the backup array, its header */
    struct r1_window_chk c;
    size_t pos = 0, on = 0;
    struct r1_result r;
    FILE *f = fopen("fixtures/j716s_gpt_raw.bin", "rb");

    CHECK(owner_slot_load(&slot));
    owner_chk(&c);
    CHECK(f && fread(&s1, 1, sizeof(s1), f) == sizeof(s1));
    if (f)
        fclose(f);
    t = s1;
    for (u32 b = 2; b < 6; b++)
        if (b == 2 + ent / 32)
            t.blk[b][ent % 32 * 128 + attr_off] ^= 0x01;
    memcpy(t.blk[6 + (ent / 32)], t.blk[2 + ent / 32], 4096);
    gfx_recrc(&t);
    for (u32 i = 0; i < 10; i++) {
        u32 b = seq_order[i];
        u64 lba = gpt_raw_lba(t.bak_arr_lba, t.bak_hdr_lba, b);
        memcpy(recs + pos, &(u32){i + 1}, 4);
        memcpy(recs + pos + 4, &lba, 8);
        memcpy(recs + pos + 12, t.blk[b], 4096);
        pos += R1_REC_BYTES;
        on += (size_t)snprintf(order + on, sizeof(order) - on, "seq %u 0x%llx\n", i + 1, (unsigned long long)lba);
        if ((int)i + 1 == flush_at)
            on += (size_t)snprintf(order + on, sizeof(order) - on, "seq 1 flush\n");
    }
    on += (size_t)snprintf(order + on, sizeof(order) - on, "seq 2 flush\n");
    CHECK_EQ(r1_replay(&s1, (struct gpt_win){OWNER_FX_AREA_FIRST, OWNER_FX_AREA_LAST}, with_cfg ? &c : NULL, recs, pos, order, &r), 0);
    return r;
}

/* Setup changes the attributes of its own Windows entry (slot 4): the validate policy commits, the disk still passes the window check with Apple's slots untouched,
 * and the refuse policy refuses every block */
TEST(replay_r1_windows_attr_change_commits)
{
    struct r1_result r = replay_with_change(4, 48, 0, true);

    CHECK_STR(r.outcome, "validate");
    CHECK_EQ(r.commits, 1);
    CHECK(r.tables_valid && r.apple_same && r.window_ok);
    CHECK_EQ(r.refuse_refused, r.writes);
}

/* the same trace with an Apple slot (APFS, slot 1) changed: refused before any hardware step, whole */
TEST(replay_r1_apple_slot_change_is_owner)
{
    struct r1_result r = replay_with_change(1, 48, 0, true);

    CHECK_STR(r.outcome, "owner");
    CHECK_STR(r.why, "apple-slot 1");
    CHECK_EQ(r.commits, 0);
}

/* a FLUSH between the primary tables and the backup ones reverts the open transaction */
TEST(replay_r1_flush_between_primary_and_backup_reverts)
{
    struct r1_result r = replay_with_change(4, 48, 5, false);

    CHECK_STR(r.outcome, "owner");
    CHECK(r.reverts > 0);
}

/* The log volume of the slot is slot 6 of the GPT, by its unique GUID and its exact LBAs, and lies outside the Windows window and outside every other entry. */
TEST(replay_log_window_is_the_log_entry_alone)
{
    static const u8 guid[16] = OWNER_FX_LOG_GUID;
    u32 hits = 0;

    load_fixture();
    CHECK_MEM(slot.log_guid, guid, 16);
    for (u32 k = 0; k < GPT_MAX_ENTRIES; k++) {
        bool is_log = !memcmp(v.e[k].uniq, guid, 16);

        if (is_log) {
            hits++;
            CHECK_EQ(k, 6);
            CHECK_EQ(v.e[k].first, slot.log_first);
            CHECK_EQ(v.e[k].last, slot.log_last);
        } else if (v.e[k].last) { /* a used entry: no LBA in common with the log range */
            CHECK(v.e[k].last < slot.log_first || v.e[k].first > slot.log_last);
        }
    }
    CHECK_EQ(hits, 1);
    CHECK(slot.log_first > slot.area_last); /* behind the Windows window */
    CHECK(slot.log_last < v.pri.last_usable);
}
