// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* the PRP builder (design 6.3): an offset in the first page, a middle element that is not whole pages (bounce), 1 MiB over 256 elements. */
#include <string.h>
#include "obans_rig.h"

static void up(void)
{
    rig_init(&R, 4096);
    CHECK_EQ(rig_start(&R), 0);
}

static u64 ld64(const u8 *p)
{
    u64 v;
    memcpy(&v, p, 8);
    return v;
}

TEST(obans_prp_offset_first_page)
{
    u8 list[4096];
    u64 prp1, prp2, base = DATA_BASE + 0x100;
    u32 tag = 99, bad = 0;
    u64 done[OBANS_MASK_WORDS];
    u8 c[10], st = 0xFF, sense[18];
    /* three elements: the first starts at offset 0x100 of its page and ends on a page boundary, the second is two whole pages, the last is a half page */
    struct obans_sg sg[3] = {{base, 0xF00}, {DATA_BASE + 0x3000, 0x2000}, {DATA_BASE + 0x8000, 0x1000}};
    u8 *buf = rig_va(DATA_BASE + 0x20000);
    memset(list, 0, sizeof(list));
    CHECK(obans_prp_direct_ok(sg, 3, 0xF00 + 0x2000 + 0x1000));
    obans_prp_fill(sg, 3, 0xF00 + 0x2000 + 0x1000, 0x777000, list, &prp1, &prp2);
    CHECK_EQ(prp1, base);
    CHECK_EQ(prp2, 0x777000);
    CHECK_EQ(ld64(list), DATA_BASE + 0x3000);
    CHECK_EQ(ld64(list + 8), DATA_BASE + 0x4000);
    CHECK_EQ(ld64(list + 16), DATA_BASE + 0x8000);
    /* end to end: 3 blocks = 0x3000 over 0xF00 + 0x2100, four pages with the offset */
    {
        struct obans_sg s2[2] = {{base, 0xF00}, {DATA_BASE + 0x3000, 0x2100}};
        up();
        cdb_rw10(c, 0x28, 40, 3);
        CHECK(obans_prp_direct_ok(s2, 2, 0x3000));
        CHECK_EQ(rig_scsi(&R, c, 10, s2, 2, buf, 0x3000, true, &tag, &st, sense), OBANS_SUBMITTED);
        CHECK_EQ(R.m.st.bounce, 0);
        CHECK_EQ(R.f.last_sqe.prp1, base);
        CHECK_EQ(rig_poll(&R, done), 1);
        CHECK_EQ(obans_complete(&R.a, tag, &st, sense, 18), 0);
        CHECK_EQ(st, OBANS_SC_GOOD);
        rig_disk_check(rig_va(base), 40, 0xF00, &bad); /* the disk bytes landed at the PAs of the list, in order */
        for (u32 i = 0; i < 0x2100; i++)
            if (rig_va(DATA_BASE + 0x3000)[i] != rig_disk_byte(40ull * 4096 + 0xF00 + i))
                bad++;
        CHECK_EQ(bad, 0);
    }
}

TEST(obans_prp_unaligned_middle_bounces)
{
    u32 tag = 99, bad = 0, ctr;
    u64 done[OBANS_MASK_WORDS];
    u8 c[10], st = 0xFF, sense[18];
    u8 host[0x2000];
    /* the first element ends in mid-page and is not the last: the hardware cannot be given this list */
    struct obans_sg sg[2] = {{DATA_BASE, 0x1800}, {DATA_BASE + 0x4000, 0x800}};
    up();
    memset(host, 0xEE, sizeof(host));
    CHECK(!obans_prp_direct_ok(sg, 2, 0x2000));
    cdb_rw10(c, 0x28, 9, 2);
    CHECK_EQ(rig_scsi(&R, c, 10, sg, 2, host, 0x2000, true, &tag, &st, sense), OBANS_SUBMITTED);
    CHECK_EQ(R.a.n_bounce, 1);
    ctr = (u32)nvme_med_mmio_read(&R.m, VANS_GSTAT_BOUNCE, 4); /* the count the guest wrote for EL2 */
    CHECK_EQ(ctr, 1);
    CHECK_EQ(R.f.last_sqe.prp1, R.mem.bounce.pa); /* the hardware writes the bounce buffer, not the scatter list */
    CHECK_EQ(rig_poll(&R, done), 1);
    CHECK_EQ(memcmp(rig_va(DATA_BASE), "\0\0\0\0", 4), 0); /* the scatter list's own pages are untouched until the copy-out, which goes to buf_va */
    CHECK_EQ(obans_complete(&R.a, tag, &st, sense, 18), 0);
    CHECK_EQ(st, OBANS_SC_GOOD);
    rig_disk_check(host, 9, 0x2000, &bad);
    CHECK_EQ(bad, 0);
    CHECK_EQ(R.a.bounce_tag, -1); /* the bounce buffer is free again */
}

TEST(obans_prp_unaligned_middle_waits_for_the_bounce_buffer)
{
    u32 tag = 99;
    u8 c[10], st = 0xFF, sense[18];
    u8 host[0x2000];
    struct obans_sg sg[2] = {{DATA_BASE, 0x1800}, {DATA_BASE + 0x4000, 0x800}};
    up();
    R.hold = true;
    cdb_rw10(c, 0x28, 9, 2);
    CHECK_EQ(rig_scsi(&R, c, 10, sg, 2, host, 0x2000, true, &tag, &st, sense), OBANS_SUBMITTED);
    CHECK_EQ(rig_scsi(&R, c, 10, sg, 2, host, 0x2000, true, &tag, &st, sense), OBANS_BUSY); /* one bounce buffer, Storport requeues */
    CHECK_EQ(R.f.n_submit, 1);
    CHECK_EQ(R.a.used[0], 1);
    CHECK_EQ(R.a.n_bounce, 1);
}

TEST(obans_prp_1mib_256_entries)
{
    struct obans_sg sg[256];
    u32 tag = 99, bad = 0;
    u64 done[OBANS_MASK_WORDS];
    u8 c[10], st = 0xFF, sense[18];
    u8 *buf = rig_va(DATA_BASE + 0x100000);
    up();
    for (u32 i = 0; i < 256; i++) { /* 256 pages in reverse order: nothing contiguous */
        sg[i].pa = DATA_BASE + (u64)(255 - i) * 4096;
        sg[i].len = 4096;
    }
    CHECK(obans_prp_direct_ok(sg, 256, 1 << 20));
    cdb_rw10(c, 0x28, 1000, 256);
    CHECK_EQ(rig_scsi(&R, c, 10, sg, 256, buf, 1 << 20, true, &tag, &st, sense), OBANS_SUBMITTED);
    CHECK_EQ(R.m.st.bounce, 0);
    CHECK_EQ(R.m.st.bad_dma, 0);
    CHECK_EQ(R.f.last_sqe.prp1, DATA_BASE + 255 * 4096ull);
    CHECK_EQ(R.f.last_sqe.cdw12 & 0xFFFF, 255);
    CHECK_EQ(ld64(R.mem.prp[tag].va), DATA_BASE + 254 * 4096ull); /* the list holds pages 1..255 */
    CHECK_EQ(ld64(R.mem.prp[tag].va + 8 * 254), DATA_BASE);
    CHECK_EQ(rig_poll(&R, done), 1);
    CHECK_EQ(obans_complete(&R.a, tag, &st, sense, 18), 0);
    CHECK_EQ(st, OBANS_SC_GOOD);
    for (u32 i = 0; i < 256; i++)
        rig_disk_check(rig_va(sg[i].pa), 1000 + i, 4096, &bad);
    CHECK_EQ(bad, 0);
    CHECK_EQ(R.m.st.bytes, 1 << 20);
}

TEST(obans_prp_offset_1mib_needs_257_pages)
{
    struct obans_sg sg[2] = {{DATA_BASE + 0x800, 0x1800}, {DATA_BASE + 0x10000, (1 << 20) - 0x1800}};
    u32 tag = 99, bad = 0;
    u64 done[OBANS_MASK_WORDS];
    u8 c[10], st = 0xFF, sense[18];
    up();
    CHECK(obans_prp_direct_ok(sg, 2, 1 << 20)); /* first ends at a page boundary, the second starts on one and is the last */
    cdb_rw10(c, 0x28, 5, 256);
    CHECK_EQ(rig_scsi(&R, c, 10, sg, 2, rig_va(DATA_BASE + 0x200000), 1 << 20, true, &tag, &st, sense), OBANS_SUBMITTED);
    CHECK_EQ(R.m.st.bad_dma, 0);
    CHECK_EQ(R.a.n_bounce, 0);
    CHECK_EQ(rig_poll(&R, done), 1);
    CHECK_EQ(obans_complete(&R.a, tag, &st, sense, 18), 0);
    rig_disk_check(rig_va(sg[0].pa), 5, 0x1800, &bad);
    for (u32 i = 0; i < sg[1].len; i++)
        if (rig_va(sg[1].pa)[i] != rig_disk_byte(5ull * 4096 + 0x1800 + i))
            bad++;
    CHECK_EQ(bad, 0);
}
