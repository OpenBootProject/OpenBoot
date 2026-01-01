// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* The G2a print of the maintainer's partitioned disk, replayed: the exact GPT bytes the S1 read from the M5 must satisfy the window check
 * with the constants built into nvme_window_cfg.h. */
#include <stdio.h>
#include <string.h>
#include "dbg_test.h"
#include "nvme_med_guard.h"
#include "nvme_window_cfg.h"
#include "gpt_fixture.h"
#include "r1_replay.h"

#define NSZE 0xE8F5C29ull /* `nvme: idns nsze` of the same print */

static struct gpt_view v;

static struct med_window_cfg owner_cfg(void)
{
    struct med_window_cfg c = {.first = NVME_WINDOW_FIRST,
                               .last = NVME_WINDOW_LAST,
                               .disk_guid = NVME_WINDOW_DISK_GUID,
                               .esp = NVME_WINDOW_ESP_GUID,
                               .win = NVME_WINDOW_WIN_GUID,
                               .msr = NVME_WINDOW_MSR_GUID,
                               .winre = NVME_WINDOW_WINRE_GUID,
                               .apple_digest = NVME_WINDOW_APPLE_DIGEST,
                               .apple_count = NVME_WINDOW_APPLE_COUNT,
                               .lba_bytes = 4096};
    return c;
}

/* the maintainer's GPT as the S1 read it; slots 0-7: ISC, APFS, ESP, MSR, Windows, WinRE, OBLLLOG, Recovery */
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
}

static void refused_with(const struct med_window_cfg *c, const char *reason)
{
    struct med_window w;
    const char *why;

    CHECK_EQ(med_window_check(&v, c, &w, &why), -1);
    CHECK_STR(why, reason);
    CHECK(!w.enabled);
}

TEST(replay_window_accepts_m5_layout)
{
    struct med_window_cfg c = owner_cfg();
    struct med_window w;
    const char *why;
    const u32 apple[4] = {0, 1, 6, 7};

    load_fixture();
    CHECK_EQ(med_window_check(&v, &c, &w, &why), 0);
    CHECK_STR(why, "");
    CHECK_EQ(w.first, NVME_WINDOW_FIRST);
    CHECK_EQ(w.last, NVME_WINDOW_LAST);
    for (u32 i = 0; i < 4; i++) /* by LBA, not by the digest: none of the four touches [first, last] */
        CHECK(v.e[apple[i]].last < w.first || v.e[apple[i]].first > w.last);
}

/* a `last` one LBA past the WinRE entry is free space on the real disk: refused with the WinRE GUID configured, and without it */
TEST(replay_window_refuses_last_in_free_space)
{
    struct med_window_cfg c = owner_cfg();

    load_fixture();
    c.last += 1;
    refused_with(&c, "winre-edge");
    memset(c.winre, 0, 16);
    refused_with(&c, "last-edge");
    c.last = NVME_WINDOW_LAST; /* the same disk with the WinRE GUID left out of the cfg is fine: the last entry ends the window */
    CHECK_EQ(med_window_check(&v, &c, &(struct med_window){0}, &(const char *){0}), 0);
}

/* the entries carrying the maintainer's GUIDs must have the types of the real disk: ESP, Basic Data, Windows Recovery */
TEST(replay_window_refuses_wrong_type_on_a_named_entry)
{
    struct med_window_cfg c = owner_cfg();
    u8 esp[16], basic[16], winre[16];

    load_fixture();
    memcpy(esp, v.e[2].type, 16);
    memcpy(basic, v.e[4].type, 16);
    memcpy(winre, v.e[5].type, 16);
    memcpy(v.e[2].type, basic, 16);
    refused_with(&c, "esp-type");
    memcpy(v.e[2].type, esp, 16);
    memcpy(v.e[4].type, winre, 16);
    refused_with(&c, "win-type");
    memcpy(v.e[4].type, basic, 16);
    memcpy(v.e[5].type, basic, 16);
    refused_with(&c, "winre-type");
}

/* An R1 trace made from the maintainer's real GPT: Setup writes the two tables with one entry changed, as the rehearsal log would extract them
 * (r1_gpt_writes.bin records and r1_order.txt lines). slot, attr_off: the 128-byte entry that is changed and the byte of it; flush_at: after how
 * many block writes a FLUSH is logged (0: none). */
static struct r1_result replay_with_change(u32 slot, u32 attr_off, int flush_at, bool with_cfg)
{
    static struct gpt_raw s1, t;
    static u8 recs[11 * R1_REC_BYTES];
    static char order[512];
    const u32 seq_order[11] = {2, 3, 4, 5, 1, 6, 7, 8, 9, 10, 0}; /* the primary array, its header, the backup array, its header */
    struct med_window_cfg c = owner_cfg();
    size_t pos = 0, on = 0;
    struct r1_result r;
    FILE *f = fopen("fixtures/j716s_gpt_raw.bin", "rb");

    CHECK(f && fread(&s1, 1, sizeof(s1), f) == sizeof(s1));
    if (f)
        fclose(f);
    t = s1;
    for (u32 b = 2; b < 6; b++)
        if (b == 2 + slot / 32)
            t.blk[b][slot % 32 * 128 + attr_off] ^= 0x01;
    memcpy(t.blk[6 + (slot / 32)], t.blk[2 + slot / 32], 4096);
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
    CHECK_EQ(r1_replay(&s1, (struct gpt_win){NVME_WINDOW_FIRST, NVME_WINDOW_LAST}, with_cfg ? &c : NULL, recs, pos, order, &r), 0);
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

/* The scratch window of the native ANS write tests is slot 6 (OBLLLOG) of the maintainer's GPT, by its unique GUID and its exact LBAs, and lies outside the
 * Windows window and outside every other entry. */
TEST(replay_scratch_window_is_the_oblllog_entry_alone)
{
    static const u8 guid[16] = NVME_WINDOW_SCRATCH_GUID;
    u32 hits = 0;

    load_fixture();
    for (u32 k = 0; k < GPT_MAX_ENTRIES; k++) {
        bool is_scratch = !memcmp(v.e[k].uniq, guid, 16);

        if (is_scratch) {
            hits++;
            CHECK_EQ(k, 6);
            CHECK_EQ(v.e[k].first, NVME_WINDOW_SCRATCH_FIRST);
            CHECK_EQ(v.e[k].last, NVME_WINDOW_SCRATCH_LAST);
        } else if (v.e[k].last) { /* a used entry: no LBA in common with the scratch range */
            CHECK(v.e[k].last < NVME_WINDOW_SCRATCH_FIRST || v.e[k].first > NVME_WINDOW_SCRATCH_LAST);
        }
    }
    CHECK_EQ(hits, 1);
    CHECK(NVME_WINDOW_SCRATCH_FIRST > NVME_WINDOW_LAST); /* behind the Windows window */
    CHECK(NVME_WINDOW_SCRATCH_LAST < v.pri.last_usable);
}
