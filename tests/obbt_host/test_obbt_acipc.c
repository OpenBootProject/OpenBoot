// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* ACIPC encoders and decoders of win/network/obbt-n1/core against the bytes of runs wlan2-g3 and wlan2-i2 (the research notes Part 7, 9) and
 * the reference implementation openboot/src/wlan_up.c (bt_td, bt_open, cmd_fn's context info). */
#include <string.h>
#include "dbg_test.h"
#include "obbt_core.h"

static u16 rd16(const u8 *p) { return (u16)(p[0] | p[1] << 8); }
static u32 rd32(const u8 *p) { return (u32)p[0] | (u32)p[1] << 8 | (u32)p[2] << 16 | (u32)p[3] << 24; }
static u64 rd64(const u8 *p) { return (u64)rd32(p) | (u64)rd32(p + 4) << 32; }

TEST(context_info_is_the_el2_layout)
{
    u8 c[0x100];
    u64 dev = 0x123456000ull;

    memset(c, 0xee, sizeof c);
    obbt_ctx_build(c, dev);
    CHECK_EQ(rd16(c + 0x00), 0x300);
    CHECK_EQ(rd16(c + 0x02), 0x68);
    CHECK_EQ(rd64(c + 0x08), dev + 0x68);
    CHECK_EQ(rd64(c + 0x10), dev + 0x78); /* completion heads */
    CHECK_EQ(rd64(c + 0x18), dev + 0x7a); /* transfer tails */
    CHECK_EQ(rd64(c + 0x20), dev + 0x9a); /* completion tails */
    CHECK_EQ(rd64(c + 0x28), dev + 0x9c); /* transfer heads */
    CHECK_EQ(rd16(c + 0x30), 1);
    CHECK_EQ(rd16(c + 0x32), 16);
    CHECK_EQ(rd64(c + 0x34), dev + 0x2000);
    CHECK_EQ(rd64(c + 0x3c), dev + 0x1000);
    CHECK_EQ(rd16(c + 0x44), 16);
    CHECK_EQ(rd16(c + 0x46), 16);
    CHECK_EQ(rd16(c + 0x48), 0);
    CHECK_EQ(rd16(c + 0x4a), 0xffff);
    CHECK_EQ(rd32(c + 0x4c), 0);
    CHECK_EQ(rd32(c + 0x50), 0x04000000); /* sizes 0, 0, 0, 4 */
    CHECK_EQ(rd32(c + 0x54), 0);
    CHECK_EQ(rd64(c + 0x58), 0);
    CHECK_EQ(rd64(c + 0x60), 0);
    for (int i = 0x68; i < 0x100; i++)
        CHECK_EQ(c[i], 0);
}

TEST(size_fields_match_run_i2)
{
    static const struct { u32 bytes; u8 v, sh; } t[] = {
        {260, 0x41, 0}, {2592, 81, 3}, {1024, 0x10, 4}, {1304, 0xa3, 1}, {724, 0xb5, 0}, {256, 4, 4}, {268, 67, 0},
    };
    for (unsigned i = 0; i < sizeof t / sizeof t[0]; i++) {
        u8 v = 0, sh = 0;
        obbt_size_field(t[i].bytes, &v, &sh);
        CHECK_EQ(v, t[i].v);
        CHECK_EQ(sh, t[i].sh);
    }
}

TEST(open_message_hci_rx_matches_run_g3)
{
    u8 m[OBBT_OPEN_LEN], want[OBBT_OPEN_LEN];
    const struct obbt_ring_def *r = &obbt_rings[OBBT_HCI_RX];

    CHECK_EQ(r->id, 7);
    CHECK_EQ(r->n, 17);
    memset(want, 0, sizeof want);
    want[0] = 1; want[2] = 0x41;
    want[4] = 7; want[6] = 7;
    want[8] = 0x00; want[9] = 0x50; want[10] = 0x08; want[11] = 0x43; /* 0x43085000 */
    memset(want + 0x10, 0xff, 8);
    want[0x18] = 17;
    want[0x1a] = 0xff; want[0x1b] = 0xff;
    want[0x1c] = 7;
    want[0x1e] = 0x40;
    memset(m, 0xcc, sizeof m);
    obbt_open_msg(m, r, 0x43085000ull);
    CHECK_MEM(m, want, sizeof want);
}

TEST(open_message_acl_scales_the_footer)
{
    u8 m[OBBT_OPEN_LEN];

    obbt_open_msg(m, &obbt_rings[OBBT_ACL_TX], 0x1000);
    CHECK_EQ(m[2], 81);
    CHECK_EQ(m[3], 3 << 4);
    CHECK_EQ(rd16(m + 4), 2);
    CHECK_EQ(rd16(m + 0x18), 9);
}

TEST(descriptor_matches_run_g3)
{
    u8 e[16];
    /* the empty receive element: "flags 0, length 0, address ~0, tag = index"; the hci-tx command 0x0c03 element "00000302 ..." */
    obbt_td(e, 0, 0, OBBT_NO_ADDR, 5);
    CHECK_EQ(rd32(e), 0);
    CHECK_EQ(rd64(e + 4), OBBT_NO_ADDR);
    CHECK_EQ(rd32(e + 12), 5);
    obbt_td(e, OBBT_TD_INLINE, 3, OBBT_NO_ADDR, 0);
    CHECK_EQ(rd32(e), 0x00000302);
    obbt_td(e, OBBT_TD_OOL, 0x34, 0x43003000ull, 1);
    CHECK_EQ(rd32(e), 0x00003401);
    CHECK_EQ(rd64(e + 4), 0x43003000ull);
    CHECK_EQ(rd32(e + 12), 1);
}

TEST(completion_descriptor_of_run_g3)
{
    /* "00000401 00340001 00000000 00000000": the hci-tx open's completion */
    static const u8 cd[16] = {0x01, 0x04, 0x00, 0x00, 0x01, 0x00, 0x34, 0x00, 0x00, 0x00, 0, 0, 0, 0, 0, 0};
    struct obbt_cd d;

    obbt_cd_decode(cd, &d);
    CHECK_EQ(d.flags, 1);
    CHECK_EQ(d.status, 4);
    CHECK(obbt_status_ok(d.status));
    CHECK_EQ(d.ring, 0);
    CHECK_EQ(d.tag, 1);
    CHECK_EQ(d.len, 0x34);
    CHECK(!obbt_status_ok(0x0a)); /* code 5 */
}

TEST(rx_element_of_run_g3)
{
    /* "00000600 ffffffff ffffffff 04000000 len 6: 0e 04 01 03 0c 00" */
    u8 e[16 + 260];
    const u8 *d = NULL;
    u32 len = 0;
    u8 st = 0;
    static const u8 evt[6] = {0x0e, 0x04, 0x01, 0x03, 0x0c, 0x00};

    memset(e, 0, sizeof e);
    obbt_td(e, 0, 6, OBBT_NO_ADDR, 0);
    e[15] = 0x04;
    memcpy(e + 16, evt, 6);
    CHECK_EQ(obbt_elem_payload(e, 260, &d, &len, &st), 0);
    CHECK_EQ(len, 6);
    CHECK(d == e + 16);
    CHECK_EQ(st, 4);
    e[1] = 0x05; e[2] = 0x01; /* 261 > footer */
    CHECK_EQ(obbt_elem_payload(e, 260, &d, &len, &st), -1);
    obbt_td(e, 0, 6, OBBT_NO_ADDR, 0);
    e[15] = 0x0a;
    CHECK_EQ(obbt_elem_payload(e, 260, &d, &len, &st), -1);
}

TEST(index_arithmetic_at_the_wrap)
{
    CHECK_EQ(obbt_next(3, 5), 4);
    CHECK_EQ(obbt_next(4, 5), 0);
    CHECK_EQ(obbt_used(1, 3, 5), 3);
    CHECK_EQ(obbt_used(3, 3, 5), 0);
    CHECK_EQ(obbt_room(3, 3, 5), 4);
    CHECK_EQ(obbt_room(2, 3, 5), 0);
    CHECK_EQ(obbt_room(16, 0, 17), 0);
    /* module index between the host tail and head, forward, wrapping */
    CHECK(obbt_index_ok(3, 3, 1, 5));
    CHECK(obbt_index_ok(4, 3, 1, 5));
    CHECK(obbt_index_ok(0, 3, 1, 5));
    CHECK(obbt_index_ok(1, 3, 1, 5));
    CHECK(!obbt_index_ok(2, 3, 1, 5));
    CHECK(!obbt_index_ok(5, 3, 1, 5));
    CHECK(obbt_index_ok(16, 0, 16, 17));
    CHECK(!obbt_index_ok(1, 0, 0, 17));
}

TEST(layout_is_page_aligned_and_fits)
{
    u32 off[OBBT_NRINGS], size = obbt_layout(off);

    CHECK_EQ(off[OBBT_HCI_RX], 0x4000);
    for (int i = 0; i < OBBT_NRINGS; i++) {
        CHECK_EQ(off[i] & 0xfff, 0);
        if (i)
            CHECK(off[i] >= off[i - 1] + obbt_rings[i - 1].n * obbt_esz(&obbt_rings[i - 1]));
    }
    CHECK(size >= off[OBBT_NRINGS - 1] + obbt_rings[OBBT_NRINGS - 1].n * obbt_esz(&obbt_rings[OBBT_NRINGS - 1]));
    CHECK_EQ(size & 0xfff, 0);
    CHECK(size <= 0x20000);
}

/* a parked transport is taken over only when its record agrees with the buffer's index arrays */
TEST(keep_record_is_checked_against_the_index_arrays)
{
    static u8 buf[0x21000];
    u32 off[OBBT_NRINGS], size = obbt_layout(off) + OBBT_KEEP_SZ;
    struct obbt_keep *k = (struct obbt_keep *)(buf + size - OBBT_KEEP_SZ);

    CHECK(size <= sizeof buf && sizeof *k <= OBBT_KEEP_SZ);
    memset(buf, 0, sizeof buf);
    CHECK_EQ(obbt_keep_check(k, buf, size), 1); /* no record */
    k->magic = OBBT_KEEP_MAGIC;
    k->ver = OBBT_KEEP_VER;
    k->size = size;
    k->state = OBBT_KEEP_LIVE;
    CHECK_EQ(obbt_keep_check(k, buf, size), 2); /* an instance that went away without parking */
    k->state = OBBT_KEEP_PARKED;
    k->mtrHead = 8;
    k->mcrTail = 8;
    CHECK_EQ(obbt_keep_check(k, buf, size), 3); /* the buffer's own message indices are not the record's */
    buf[OBBT_IDX_TR_HEAD] = 8;
    buf[OBBT_IDX_CR_TAIL] = 8;
    buf[OBBT_IDX_TR_TAIL] = 8;
    buf[OBBT_IDX_CR_HEAD] = 9; /* the module may have left an event on the MCR */
    for (int i = 0; i < OBBT_NRINGS; i++) { /* receive rings full of empty elements, transmit rings empty */
        k->tail[i] = 3;
        k->head[i] = (u16)(obbt_rings[i].rx ? 2 : 3);
        buf[OBBT_IDX_TR_HEAD + 2 * obbt_rings[i].id] = (u8)k->head[i];
        buf[OBBT_IDX_TR_TAIL + 2 * obbt_rings[i].id] = 3;
    }
    CHECK_EQ(obbt_keep_check(k, buf, size), 0);
    buf[OBBT_IDX_TR_TAIL + 2 * obbt_rings[OBBT_HCI_RX].id] = 5; /* events arrived while nobody ran the rings */
    CHECK_EQ(obbt_keep_check(k, buf, size), 0);
    buf[OBBT_IDX_TR_TAIL + 2 * obbt_rings[OBBT_HCI_TX].id] = 4; /* the module passed what the host queued */
    CHECK_EQ(obbt_keep_check(k, buf, size), 4);
    buf[OBBT_IDX_TR_TAIL + 2 * obbt_rings[OBBT_HCI_TX].id] = 3;
    buf[OBBT_IDX_TR_HEAD + 2 * obbt_rings[OBBT_SCO_TX].id] = 4; /* a host index that is not the record's */
    CHECK_EQ(obbt_keep_check(k, buf, size), 4);
    buf[OBBT_IDX_TR_HEAD + 2 * obbt_rings[OBBT_SCO_TX].id] = 3;
    CHECK_EQ(obbt_keep_check(k, buf, size + 0x1000), 1); /* another layout */
    k->ver++;
    CHECK_EQ(obbt_keep_check(k, buf, size), 1);
    k->ver--;
    CHECK_EQ(obbt_keep_check(k, buf, size), 0);
}

TEST(start_mode_by_stage_status_and_record)
{
    CHECK_EQ(obbt_start_mode(2, 0, 0), OBBT_START_COLD);
    CHECK_EQ(obbt_start_mode(2, 0, 2), OBBT_START_COLD); /* a fresh function, whatever is kept */
    CHECK_EQ(obbt_start_mode(2, 2, 0), OBBT_START_WARM);
    CHECK_EQ(obbt_start_mode(2, 2, 2), OBBT_START_NONE);
    CHECK_EQ(obbt_start_mode(2, 1, 0), OBBT_START_NONE);
    CHECK_EQ(obbt_start_mode(3, 0, 0), OBBT_START_NONE);
}
