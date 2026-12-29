// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include <stdio.h>
#include <string.h>
#include "agx_chan.h"
#include "agx_fwinit.h"
#include "agx_mm.h"
#include "agx_rtkit.h"
#include "agx_test.h"
#include "agx_winram.h"
#include "fake_os.h"

static fake_os f;

TEST(select_row_accepted_pairs) {
    /* one row per accepted (chip, sub) pair: */
    static const struct { uint32_t chip, sub; const char *name, *tag; } want[] = {
        {0x18, 1, "g17s", "a010"}, {0x18, 3, "g17s", "a010"}, {0x18, 4, "g17s", "a010"},
        {0x19, 1, "g17c", "a000"}, {0x19, 3, "g17c", "a000"}, {0x19, 4, "g17c", "a000"},
        {0x1a, 1, "g17d", "a020"}, {0x1a, 2, "g17d", "a020"},
    };
    const agx_fw_row *row;

    for (size_t i = 0; i < sizeof want / sizeof want[0]; i++) {
        row = NULL;
        CHECK_EQ(agx_fwinit_select_row(want[i].chip, want[i].sub, &row), AGX_OK);
        CHECK(row != NULL);
        CHECK_EQ(row->chip_id, want[i].chip);
        CHECK_EQ(row->subvariant, want[i].sub);
        CHECK_STR(row->name, want[i].name);
        CHECK_STR(row->image_tag, want[i].tag);
    }
}

TEST(select_row_rejected_pairs) {
    const agx_fw_row *row = NULL;

    CHECK_EQ(agx_fwinit_select_row(AGX_FW_CHIP_G17S, AGX_FW_SUB_C0, &row), AGX_EINVAL); /* C0 decoded, rejected */
    CHECK_EQ(agx_fwinit_select_row(AGX_FW_CHIP_G17D, AGX_FW_SUB_B0, &row), AGX_EINVAL);
    CHECK(row == NULL);
}

TEST(select_row_m5pro_chip_unresolved) {
    const agx_fw_row *row = NULL;

    /* the M5 Pro's CHIP_INFO_0 value is in no observation line: an unread chip id has no row */
    CHECK_EQ(agx_fwinit_select_row(AGX_FW_CHIP_UNKNOWN, 0, &row), AGX_EUNRESOLVED);
    CHECK_EQ(agx_fwinit_select_row(AGX_FW_CHIP_G17G, AGX_FW_SUB_A0, &row), AGX_EUNRESOLVED);
    CHECK(row == NULL);
}

static const agx_fwinit_params role0 = {
    .role = 0,
    .record_area_fwva = 0x1000,
    .shared_state_fwva = 0x3000,
    .tuning_fwva = 0x4000,
    .gart = {0x60, 0x70, 0x80, 0x90, 0xa0, 0xb0, 0xc0, 0xd0, 0xe0, 0xf0, 0x100, 0x110, 0x120},
    .flags_fwva = 0x21000,
    .region_e730_fwva = 0x22000,
    .region_780_fwva = 0x23000,
    .region_a8_fwva = 0x24000,
};

TEST(build_role0_slots) {
    uint64_t b[AGX_INIT_QWORDS];

    for (int i = 0; i < AGX_INIT_QWORDS; i++)
        b[i] = 0xffffffffffffffffULL;
    CHECK_EQ(agx_fwinit_build(&role0, b), AGX_OK);
    CHECK_EQ(b[0], 0x0c8e0339872804c0ULL);
    CHECK_EQ(b[1], 0x1000);
    CHECK_EQ(b[2], 0);
    CHECK_EQ(b[3], 0x3000);
    CHECK_EQ(b[4], 0x4000);
    CHECK_EQ(b[5], 0x0000000100000000ULL);
    for (int i = 0; i < 13; i++)
        CHECK_EQ(b[6 + i], 0x60 + 0x10 * i);
    CHECK_EQ(b[19], 0);
    CHECK_EQ(b[20], 0);
    CHECK_EQ(b[21], 0x21000);
    CHECK_EQ(b[22], 0x22000);
    CHECK_EQ(b[23], 0);
    CHECK_EQ(b[24], 0);
}

TEST(build_role1_differs_in_role_slots) {
    uint64_t b[AGX_INIT_QWORDS];
    agx_fwinit_params p = role0;

    for (int i = 0; i < AGX_INIT_QWORDS; i++)
        b[i] = 0xffffffffffffffffULL;
    p.role = 1;
    CHECK_EQ(agx_fwinit_build(&p, b), AGX_OK);
    CHECK_EQ(b[2], 0);
    CHECK_EQ(b[19], 0);
    CHECK_EQ(b[20], 0);
    CHECK_EQ(b[5], 0x0000000100000001ULL);
    CHECK_EQ(b[22], 0);
    CHECK_EQ(b[23], 0x23000);
    CHECK_EQ(b[24], 0x24000);
    p.role = 2;
    CHECK_EQ(agx_fwinit_build(&p, b), AGX_EINVAL);
}

TEST(gart_build_thirteen_qwords_byte_exact) {
    uint64_t g[AGX_INIT_GART_QWORDS];

    /* (22.4 13-row table, after the re-check mcp-20261109-021448-agxkmd-gart-mask-recheck,
     * run-640bb6a4b5d2427c): level mask *(u64*)0x71537d8 = 0x3ffffffc000, so q9/q13/q17 end in the dword 0x3ff */
    CHECK_EQ(agx_fwinit_gart_build(14, g), AGX_OK);
    CHECK_EQ(g[0], 0x240e0e08030c1000ULL);  /* q6  */
    CHECK_EQ(g[1], 0x0000000140000040ULL);  /* q7  */
    CHECK_EQ(g[2], 0xffffc00000000000ULL);  /* q8  */
    CHECK_EQ(g[3], 0x00000000000003ffULL);  /* q9, CORRECTED (was 0x3f) */
    CHECK_EQ(g[4], 0x190e0e08000003f0ULL);  /* q10 */
    CHECK_EQ(g[5], 0x0000000140000800ULL);  /* q11 */
    CHECK_EQ(g[6], 0xffffc00000000000ULL);  /* q12 */
    CHECK_EQ(g[7], 0xfe000000000003ffULL);  /* q13, CORRECTED (was 0xfe0000000000003f) */
    CHECK_EQ(g[8], 0x0e0e0e080000000fULL);  /* q14 */
    CHECK_EQ(g[9], 0x0000000140000800ULL);  /* q15 */
    CHECK_EQ(g[10], 0xffffc00000000000ULL); /* q16 */
    CHECK_EQ(g[11], 0x01ffc000000003ffULL); /* q17, CORRECTED (was 0x01ffc0000000003f) */
    CHECK_EQ(g[12], 0);                     /* q18, explicit terminator */
}

TEST(gart_build_level_mask_is_the_union_of_the_three_level_index_masks) {
    uint64_t g[AGX_INIT_GART_QWORDS];
    const uint64_t mask = 0x3f000000000ULL | 0xffe000000ULL | 0x1ffc000ULL; /* */
    uint8_t b[AGX_INIT_GART_QWORDS * 8];
    uint64_t v;

    CHECK_EQ(mask, 0x3ffffffc000ULL);
    CHECK_EQ(agx_fwinit_gart_build(14, g), AGX_OK);
    for (unsigned i = 0; i < sizeof b; i++)
        b[i] = (uint8_t)(g[i / 8] >> (8 * (i % 8)));
    /* the u64 at object +0x2c/+0x4c/+0x6c, byte offset 0x14/0x34/0x54 of the block; the slice bytes are
     * 00 c0 ff ff ff 03 00 00 */
    for (unsigned off = 0x14; off <= 0x54; off += 0x20) {
        v = 0;
        for (unsigned i = 0; i < 8; i++)
            v |= (uint64_t)b[off + i] << (8 * i);
        CHECK_EQ(v, mask);
        CHECK_EQ(b[off + 4], 0xff);
        CHECK_EQ(b[off + 5], 0x03);
    }
}

TEST(gart_build_page_fields_follow_page_shift_global_and_not_the_gart_page_size) {
    uint64_t g14[AGX_INIT_GART_QWORDS], g12[AGX_INIT_GART_QWORDS], g17[AGX_INIT_GART_QWORDS];

    (void)agx_fwinit_gart_build(14, g14);
    (void)agx_fwinit_gart_build(12, g12);
    CHECK_EQ(g12[0], g14[0]); /* page size 0x1000 / shift 0xc are the GART's own, independent of the shift (:1751-1752) */
    CHECK_EQ(g12[1], 0x0000000110000040ULL);  /* u16 +0x22 = 1 << 12 */
    CHECK_EQ(g12[5], 0x0000000110000200ULL);  /* u16 +0x40 = (1 << 12) >> 3, +0x42 = 1 << 12 */
    CHECK_EQ(agx_fwinit_gart_build(16, g17), AGX_EINVAL); /* the u16 fields cannot hold 1 << 16 */
}

TEST(tables_have_the_kb_counts_and_spot_entries) {
    uint64_t sum1 = 0, sum2 = 0;

    CHECK_EQ(AGX_FWINIT_T1_ENTRIES, 25);
    CHECK_EQ(AGX_FWINIT_T2_ENTRIES, 38);
    for (int i = 0; i < AGX_FWINIT_T1_ENTRIES; i++)
        sum1 += agx_fwinit_t1[i].size;
    for (int i = 0; i < AGX_FWINIT_T2_ENTRIES; i++)
        sum2 += agx_fwinit_t2[i].size;
    CHECK_EQ(sum1, 0x32be0);   /* table 1: entry 7 is 0 (getSizeOfFWBRNTable), so the sum is that of the other 24; computed from the observation rows */
    CHECK_EQ(sum2, 0x1776c0);
    CHECK_EQ(agx_fwinit_t1[0].size, 0x2850);
    CHECK_EQ(agx_fwinit_t1[AGX_FWINIT_T1_FWBRN].size, 0); /* [PROVEN byte-exact] */
    CHECK_EQ(agx_fwinit_t1[AGX_FWINIT_T1_FWBRN].cpu_slot, 0x2f8);
    CHECK_EQ(agx_fwinit_t1[AGX_FWINIT_T1_STATE_ROLE0].size, 0x4c0);
    CHECK_EQ(agx_fwinit_t1[AGX_FWINIT_T1_STATE_ROLE0].gpu_slot, 0xa98);
    CHECK_EQ(agx_fwinit_t1[AGX_FWINIT_T1_STATE_ROLE1].gpu_slot, 0xbc8);
    CHECK_EQ(agx_fwinit_t2[AGX_FWINIT_T2_FLAGS_ROLE0].gpu_slot, 0xab0); /* fw+0xaa8, the power-off flag region */
    CHECK_EQ(agx_fwinit_t2[AGX_FWINIT_T2_E730].size, 0xe730);
    CHECK_EQ(agx_fwinit_t2[AGX_FWINIT_T2_780].size, 0x780);
    CHECK_EQ(agx_fwinit_t2[AGX_FWINIT_T2_A8].size, 0xa8);
    CHECK_EQ(agx_fwinit_t2[AGX_FWINIT_T2_FLAGS_ROLE1].cpu_slot, 0xbd8);
    CHECK_EQ(agx_fwinit_t2[37].size, 8);
    CHECK_EQ(agx_fwinit_cfg.size, 0x1ca0);
    CHECK_EQ(agx_fwinit_cfg.gpu_slot, 0x380);
    CHECK_EQ(agx_fwinit_e4.size, 0xe4);
    CHECK_EQ(agx_fwinit_e4.gpu_slot, 0xf78); /* slots reversed in the kext */
}

/* AU4-4: the VA bases are params.va8_base / va9_base, 0 = the kext gart record bases (was gpu_va_base = 0x10000000, bank 0) */
static struct agx_fwinit make_fw(void)
{
    return (struct agx_fwinit){.role = 0, .gart = {[0] = 0x4000}};
}

TEST(alloc_packs_table_1_at_64_bytes_in_table_order_and_page_rounds) {
    agx_dev dev = {.os = &f.os};
    struct agx_fwinit fw = make_fw();

    fake_os_init(&f);
    CHECK_EQ(agx_fwinit_alloc(&dev, &fw), AGX_OK);
    CHECK_EQ(fw.t1_off[0], 0);
    CHECK_EQ(fw.t1_off[1], 0x2880);  /* 0x2850 rounded up to 64 */
    CHECK_EQ(fw.t1_off[7], 0x182c0);
    CHECK_EQ(fw.t1_off[AGX_FWINIT_T1_STATE_ROLE0], 0x2a380);
    CHECK_EQ(fw.t1_off[22], 0x2a840);
    CHECK_EQ(fw.t1_off[AGX_FWINIT_T1_STATE_ROLE1], 0x2e840);
    CHECK_EQ(fw.t1_off[24], 0x2ed00);
    CHECK_EQ(fw.res[AGX_FWRES_T1].bytes, 0x34000);
    agx_fwinit_free(&dev, &fw);
}

TEST(alloc_packs_table_2_and_the_singles) {
    agx_dev dev = {.os = &f.os};
    struct agx_fwinit fw = make_fw();

    fake_os_init(&f);
    CHECK_EQ(agx_fwinit_alloc(&dev, &fw), AGX_OK);
    CHECK_EQ(fw.t2_off[0], 0);
    CHECK_EQ(fw.t2_off[AGX_FWINIT_T2_E730], 0x340);
    CHECK_EQ(fw.t2_off[AGX_FWINIT_T2_780], 0xea80);
    CHECK_EQ(fw.t2_off[AGX_FWINIT_T2_FLAGS_ROLE0], 0xf200);
    CHECK_EQ(fw.t2_off[AGX_FWINIT_T2_FLAGS_ROLE1], 0xc34c0);
    CHECK_EQ(fw.t2_off[AGX_FWINIT_T2_A8], 0x1777c0);
    CHECK_EQ(fw.t2_off[37], 0x177880);
    CHECK_EQ(fw.res[AGX_FWRES_T2].bytes, 0x178000);
    CHECK_EQ(fw.res[AGX_FWRES_CFG].bytes, 0x4000);  /* 0x1ca0 page-rounded, its own resource (flags 0x22) */
    CHECK_EQ(fw.res[AGX_FWRES_E4].bytes, 0x4000);
    CHECK_EQ(fw.res[AGX_FWRES_RECORD].bytes, 0x4000); /* 1 << max(S, G) = 0x4000, flags 0x13 */
    CHECK_EQ(fw.res[AGX_FWRES_BLOCK].bytes, 0x4000);
    agx_fwinit_free(&dev, &fw);
}

TEST(alloc_packs_the_size_0_entry_7_without_a_slot) {
    agx_dev dev = {.os = &f.os};
    struct agx_fwinit fw = make_fw();

    fake_os_init(&f);
    CHECK_EQ(agx_fwinit_alloc(&dev, &fw), AGX_OK); /* no sizing input: the allocation does not stop at entry 7 */
    CHECK_EQ(fw.t1_off[6], 0x17ac0);
    CHECK_EQ(fw.t1_off[AGX_FWINIT_T1_FWBRN], 0x182c0); /* 0x17ac0 + 0x800 */
    CHECK_EQ(fw.t1_off[8], fw.t1_off[AGX_FWINIT_T1_FWBRN]); /* size 0: entry 8 takes the same offset, not the next 64-byte slot */
    CHECK_EQ(fw.t1_off[9], 0x18380);                        /* entry 8 (0x88) rounds up to 0xc0 */
    agx_fwinit_free(&dev, &fw);
}

TEST(alloc_role1_is_not_booted_and_allocates_nothing) {
    agx_dev dev = {.os = &f.os};
    struct agx_fwinit fw = make_fw();

    fake_os_init(&f);
    fw.role = 1; /*: the 3D/TA/CL kicks go through role 0 only */
    CHECK_EQ(agx_fwinit_alloc(&dev, &fw), AGX_EUNRESOLVED);
    CHECK_EQ(f.live_allocs, 0);
}

/* AU4-4 (renamed from alloc_assigns_gpu_vas_back_to_back_and_params_from_the_entry_offsets): back to back inside each kext gart range, no
 * longer one bank-0 run in enum order; the params still follow the entry offsets */
TEST(alloc_assigns_gpu_vas_back_to_back_per_range_and_params_from_the_entry_offsets) {
    agx_dev dev = {.os = &f.os};
    struct agx_fwinit fw = make_fw();
    uint64_t at8 = AGX_MM_FW8_BASE, at9 = AGX_MM_FW9_BASE;

    fake_os_init(&f);
    CHECK_EQ(agx_fwinit_alloc(&dev, &fw), AGX_OK);
    CHECK_EQ(f.live_allocs, AGX_FWRES_COUNT);
    for (int i = 0; i < AGX_FWRES_COUNT; i++) {
        uint64_t *at = (i == AGX_FWRES_T1 || i == AGX_FWRES_E4) ? &at9 : &at8;

        CHECK_EQ(fw.res[i].fwva, *at);
        CHECK_EQ(fw.res[i].pa, (uintptr_t)fw.res[i].va | FAKE_OS_PA_TAG);
        *at += fw.res[i].bytes;
    }
    CHECK_EQ(fw.res[AGX_FWRES_T1].fwva, AGX_MM_FW9_BASE);
    CHECK_EQ(fw.res[AGX_FWRES_BLOCK].fwva, AGX_MM_FW8_BASE + 0x178000 + 0x4000 + 0x4000);
    CHECK_EQ(agx_fwinit_block_gpu_va(&fw), fw.res[AGX_FWRES_BLOCK].fwva);
    CHECK_EQ(fw.params.record_area_fwva, fw.res[AGX_FWRES_RECORD].fwva);
    CHECK_EQ(fw.params.tuning_fwva, fw.res[AGX_FWRES_CFG].fwva);
    CHECK_EQ(fw.params.shared_state_fwva, AGX_MM_FW9_BASE + 0x2a380);
    CHECK_EQ(fw.params.flags_fwva, fw.res[AGX_FWRES_T2].fwva + 0xf200);
    CHECK_EQ(fw.params.region_e730_fwva, fw.res[AGX_FWRES_T2].fwva + 0x340);
    CHECK_EQ(fw.params.gart[0], 0x4000);
    agx_fwinit_free(&dev, &fw);
    CHECK_EQ(f.live_allocs, 0);
}

TEST(alloc_zero_fills_every_buffer_even_when_the_os_hands_out_dirty_memory) {
    agx_dev dev = {.os = &f.os};
    struct agx_fwinit fw = make_fw();

    fake_os_init(&f);
    f.dirty_allocs = 1;
    CHECK_EQ(agx_fwinit_alloc(&dev, &fw), AGX_OK);
    for (int i = 0; i < AGX_FWRES_COUNT; i++) {
        const uint8_t *p = fw.res[i].va;
        size_t nz = 0;

        for (size_t k = 0; k < fw.res[i].bytes; k++)
            nz += p[k] != 0;
        CHECK_EQ(nz, 0);
    }
    agx_fwinit_free(&dev, &fw);
}

/* AU4-4 (renamed from alloc_rejects_a_misaligned_base_and_buffers_above_the_43_bit_va: AGX_FWINIT_VA_LIMIT is gone, the bands bound the VAs) */
TEST(alloc_rejects_a_misaligned_base_and_a_bank0_base) {
    agx_dev dev = {.os = &f.os};
    struct agx_fwinit fw = make_fw();

    fake_os_init(&f);
    fw.params.va8_base = AGX_MM_FW8_BASE + 0x1000;
    CHECK_EQ(agx_fwinit_alloc(&dev, &fw), AGX_EINVAL);
    fw.params.va8_base = 0x10000000ULL; /* the old bank-0 base: the firmware CPU cannot reach it */
    CHECK_EQ(agx_fwinit_alloc(&dev, &fw), AGX_EINVAL);
    fw.params.va8_base = (1ULL << 43) - 0x4000;
    CHECK_EQ(agx_fwinit_alloc(&dev, &fw), AGX_EINVAL);
    CHECK_EQ(f.live_allocs, 0);
}

TEST(init_data_writes_the_role0_block_with_explicit_zeros_everywhere_else) {
    agx_dev dev = {.os = &f.os};
    struct agx_fwinit fw = make_fw();
    const uint64_t *b;
    const uint8_t *raw;
    size_t nz = 0;

    fake_os_init(&f);
    f.dirty_allocs = 1;
    CHECK_EQ(agx_fwinit_alloc(&dev, &fw), AGX_OK);
    CHECK_EQ(agx_fwinit_init_data(&dev, &fw), AGX_OK);
    b = fw.res[AGX_FWRES_BLOCK].va;
    CHECK_EQ(b[AGX_INIT_Q_MAGIC], AGX_INIT_MAGIC);
    CHECK_EQ(b[AGX_INIT_Q_RECORD_AREA], fw.res[AGX_FWRES_RECORD].fwva);
    CHECK_EQ(b[2], 0);
    CHECK_EQ(b[AGX_INIT_Q_SHARED_STATE], AGX_MM_FW9_BASE + 0x2a380); /* AU4-4: T1 at the range-9 base (was VA_BASE, bank 0) */
    CHECK_EQ(b[AGX_INIT_Q_TUNING], fw.res[AGX_FWRES_CFG].fwva);
    CHECK_EQ(b[AGX_INIT_Q_HOSTMAP_ROLE], 0x0000000100000000ULL);
    CHECK_EQ(b[AGX_INIT_Q_GART_FIRST], 0x4000);
    CHECK_EQ(b[19], 0);
    CHECK_EQ(b[20], 0);
    CHECK_EQ(b[AGX_INIT_Q_FLAGS], fw.res[AGX_FWRES_T2].fwva + 0xf200);
    CHECK_EQ(b[AGX_INIT_Q_REGION_E730], fw.res[AGX_FWRES_T2].fwva + 0x340);
    CHECK_EQ(b[AGX_INIT_Q_REGION_780], 0);
    CHECK_EQ(b[AGX_INIT_Q_REGION_A8], 0);
    raw = fw.res[AGX_FWRES_BLOCK].va;
    for (size_t k = AGX_INIT_QWORDS * 8; k < fw.res[AGX_FWRES_BLOCK].bytes; k++)
        nz += raw[k] != 0;
    CHECK_EQ(nz, 0); /* the rest of the 0x4000-byte block is zero too */
    agx_fwinit_free(&dev, &fw);
}

/* ---- the role-0 0x4c0 state block and the 0x1ca0 config block, observation.3 ---- */

static uint8_t *state_block(struct agx_fwinit *fw)
{
    return (uint8_t *)fw->res[AGX_FWRES_T1].va + fw->t1_off[AGX_FWINIT_T1_STATE_ROLE0];
}

static uint64_t rd64(const uint8_t *b, unsigned off)
{
    uint64_t v;

    memcpy(&v, b + off, 8);
    return v;
}

static uint32_t rd32(const uint8_t *b, unsigned off)
{
    uint32_t v;

    memcpy(&v, b + off, 4);
    return v;
}

static size_t count_not(const uint8_t *b, unsigned off, size_t n, uint8_t v)
{
    size_t k = 0;

    for (size_t i = 0; i < n; i++)
        k += b[off + i] != v;
    return k;
}

TEST(init_data_points_the_state_block_at_the_table_entries) {
    agx_dev dev = {.os = &f.os};
    struct agx_fwinit fw = make_fw();
    uint64_t t1, t2;
    const uint8_t *sb;

    fake_os_init(&f);
    CHECK_EQ(agx_fwinit_alloc(&dev, &fw), AGX_OK);
    CHECK_EQ(agx_fwinit_init_data(&dev, &fw), AGX_OK);
    sb = state_block(&fw);
    t1 = fw.res[AGX_FWRES_T1].fwva;
    t2 = fw.res[AGX_FWRES_T2].fwva;
    CHECK_EQ(rd64(sb, 0x000), t1 + 0);        /* fw+0x308: entry 0 */
    CHECK_EQ(rd64(sb, 0x008), t1 + 0x182c0);  /* fw+0x340: entry 7 */
    CHECK_EQ(rd64(sb, 0x010), t1 + 0x182c0);  /* fw+0x348: entry 8, the same VA because entry 7 has size 0 */
    CHECK_EQ(rd64(sb, 0x200), t2 + fw.t2_off[22]); /* fw+0xaa0: the GPU-out slot of table 2 entry 22 */
    CHECK_EQ(rd64(sb, 0x254), t1 + 0x2880);   /* fw+0x310: entry 1 */
    CHECK_EQ(rd64(sb, 0x25c), t1 + fw.t1_off[2]); /* fw+0x318 */
    CHECK_EQ(rd64(sb, 0x264), t1 + fw.t1_off[3]); /* fw+0x320 */
    CHECK_EQ(rd64(sb, 0x26c), t1 + fw.t1_off[5]); /* fw+0x330: entry 4 (fw+0x328) is not in the role-0 block */
    CHECK_EQ(rd64(sb, 0x274), t1 + fw.t1_off[6]); /* fw+0x338 */
    agx_fwinit_free(&dev, &fw);
}

/*: state +0x200 is the GPU-out slot of table 2 entry 22 (fw+0xaa0), a 0x79800 block; role 1's twin is entry 32 (fw+0xbd0). The 0x20
 * partner blocks (entries 15 / 25, GPU-out fw+0xab0 / fw+0xbe0) are what init qword 21 carries and are not what +0x200 holds. */
TEST(state_block_0x200_is_the_0x79800_block_of_t2_entry_22_not_the_0x20_flag_block) {
    agx_dev dev = {.os = &f.os};
    struct agx_fwinit fw = make_fw();
    const agx_fwinit_entry *e22 = &agx_fwinit_t2[AGX_FWINIT_T2_STATE200_ROLE0], *e32 = &agx_fwinit_t2[AGX_FWINIT_T2_STATE200_ROLE1];
    const agx_fwinit_entry *e15 = &agx_fwinit_t2[AGX_FWINIT_T2_FLAGS_ROLE0], *e25 = &agx_fwinit_t2[AGX_FWINIT_T2_FLAGS_ROLE1];
    uint64_t t2;
    const uint8_t *sb;

    CHECK_EQ(AGX_FWINIT_T2_STATE200_ROLE0, 22);
    CHECK_EQ(AGX_FWINIT_T2_STATE200_ROLE1, 32);
    CHECK_EQ(e22->gpu_slot, 0xaa0); /* *(fw+0xaa0) is what blk0+0x200 receives */
    CHECK_EQ(e32->gpu_slot, 0xbd0); /* *(fw+0xbd0), blk1+0x200 */
    CHECK_EQ(e22->size, 0x79800);
    CHECK_EQ(e32->size, 0x79800);
    CHECK_EQ(e15->gpu_slot, 0xab0); /* the 0x20 blocks' GPU-out slots, not +0x200's source */
    CHECK_EQ(e25->gpu_slot, 0xbe0);
    CHECK_EQ(e15->size, 0x20);
    CHECK_EQ(e25->size, 0x20);

    fake_os_init(&f);
    CHECK_EQ(agx_fwinit_alloc(&dev, &fw), AGX_OK);
    CHECK_EQ(agx_fwinit_init_data(&dev, &fw), AGX_OK);
    sb = state_block(&fw);
    t2 = fw.res[AGX_FWRES_T2].fwva;
    CHECK_EQ(rd64(sb, 0x200), t2 + fw.t2_off[AGX_FWINIT_T2_STATE200_ROLE0]);
    CHECK(rd64(sb, 0x200) != t2 + fw.t2_off[AGX_FWINIT_T2_FLAGS_ROLE0]);
    CHECK(rd64(sb, 0x200) != t2 + fw.t2_off[AGX_FWINIT_T2_FLAGS_ROLE1]);
    CHECK(rd64(sb, 0x200) != t2 + fw.t2_off[AGX_FWINIT_T2_STATE200_ROLE1]); /* role 1's block is not written into role 0's state */
    agx_fwinit_free(&dev, &fw);
}

TEST(init_data_state_block_takes_the_accelerator_inputs_and_writes_the_constant_fields) {
    agx_dev dev = {.os = &f.os};
    struct agx_fwinit fw = make_fw();
    uint8_t *sb;

    fake_os_init(&f);
    fw.params.state = (agx_fwinit_state_in){.dsid_fwva = 0x1111, .obj_fwva = {0x2222, 0x3333, 0x4444, 0x5555}, .gvdm_mode = 0x66};
    CHECK_EQ(agx_fwinit_alloc(&dev, &fw), AGX_OK);
    sb = state_block(&fw);
    memset(sb, 0xa5, AGX_CHAN_STATE_BLOCK_BYTES);
    CHECK_EQ(agx_fwinit_init_data(&dev, &fw), AGX_OK);
    CHECK_EQ(rd64(sb, 0x2d0), 0x1111);
    CHECK_EQ(rd64(sb, 0x2d8), 0x2222);
    CHECK_EQ(rd64(sb, 0x2e0), 0x3333);
    CHECK_EQ(rd64(sb, 0x2e8), 0x4444);
    CHECK_EQ(rd64(sb, 0x2f0), 0x5555);
    CHECK_EQ(rd64(sb, 0x2f8), 0);
    CHECK_EQ(rd32(sb, 0x304), 0x66);
    CHECK_EQ(rd32(sb, 0x250), 0);
    CHECK_EQ(sb[0x3e0], 0xff);
    CHECK_EQ(count_not(sb, 0x3e1, 0x88, 0), 0); /* the histogram: 17 qwords from +0x3e1, up to +0x468 */
    CHECK_EQ(sb[0x469], 0xa5);                  /* the next byte is not part of it */
    agx_fwinit_free(&dev, &fw);
}

TEST(init_data_leaves_the_ring_table_and_the_unlisted_state_bytes_alone) {
    agx_dev dev = {.os = &f.os};
    struct agx_fwinit fw = make_fw();
    uint8_t *sb;

    fake_os_init(&f);
    CHECK_EQ(agx_fwinit_alloc(&dev, &fw), AGX_OK);
    sb = state_block(&fw);
    memset(sb, 0xa5, AGX_CHAN_STATE_BLOCK_BYTES);
    CHECK_EQ(agx_fwinit_init_data(&dev, &fw), AGX_OK);
    /* +0x1a0..+0x1c8 is agx_chan_ringtab_write's; +0x471 / +0x479 are firmware-written counters */
    CHECK_EQ(count_not(sb, AGX_CHAN_RINGTAB_CONSUMER_PTR, AGX_CHAN_RINGTAB_QWORDS * 8, 0xa5), 0);
    CHECK_EQ(count_not(sb, 0x18, 0x1e8, 0xa5), 0); /* +0x18..+0x1ff, the ring table included */
    CHECK_EQ(count_not(sb, 0x208, 0x48, 0xa5), 0);
    CHECK_EQ(count_not(sb, 0x471, 0x4c0 - 0x471, 0xa5), 0);
    agx_fwinit_free(&dev, &fw);
}

TEST(init_data_config_block_takes_the_accelerator_inputs) {
    agx_dev dev = {.os = &f.os};
    struct agx_fwinit fw = make_fw();
    const uint8_t *c;

    fake_os_init(&f);
    fw.params.cfg = (agx_fwinit_cfg_in){.accel_6b0 = 0x401, .accel_6e0 = 0x77, .accel_6dc = -5, .accel_115f8 = {1, 2, 3}};
    CHECK_EQ(agx_fwinit_alloc(&dev, &fw), AGX_OK);
    CHECK_EQ(agx_fwinit_init_data(&dev, &fw), AGX_OK);
    c = fw.res[AGX_FWRES_CFG].va;
    CHECK_EQ(rd32(c, 0x30), 1);          /* accel+0x6b0 & 1 */
    CHECK_EQ(rd32(c, 0x2c), 0x77);
    CHECK_EQ(rd32(c, 0x98), 0xfffffffbu);
    CHECK_EQ(rd32(c, 0xb0), 0xfffffffbu);
    CHECK_EQ(rd64(c, 0x9a0), 1);
    CHECK_EQ(rd64(c, 0x9a8), 2);
    CHECK_EQ(rd64(c, 0x9b0), 3);
    agx_fwinit_free(&dev, &fw);
}

/* plan AU1-5, VR 2 S3 [PROVEN instruction]: the kext writes +0x34 = accel+0x6b0 bit 1, +0x38 = accel byte +0x6b9 bit 2 (<kext address>-0x6858),
 * +0x40 = 120 (<kext address>); the host cookie +0x1c99 is never written (AU1-7). */
TEST(init_data_config_block_writes_0x34_0x38_from_the_accel_bits) {
    agx_dev dev = {.os = &f.os};
    struct agx_fwinit fw = make_fw();
    const uint8_t *c;

    fake_os_init(&f);
    fw.params.cfg = (agx_fwinit_cfg_in){.accel_6b0 = 2, .accel_6b9 = 4};
    CHECK_EQ(agx_fwinit_alloc(&dev, &fw), AGX_OK);
    CHECK_EQ(agx_fwinit_init_data(&dev, &fw), AGX_OK);
    c = fw.res[AGX_FWRES_CFG].va;
    CHECK_EQ(rd32(c, 0x34), 1);
    CHECK_EQ(rd32(c, 0x38), 1);
    CHECK_EQ(rd32(c, 0x30), 0); /* bit 0 of accel_6b0 is clear */
    agx_fwinit_free(&dev, &fw);

    fake_os_init(&f);
    fw = make_fw();
    fw.params.cfg = (agx_fwinit_cfg_in){.accel_6b0 = 1, .accel_6b9 = 0xfb};
    CHECK_EQ(agx_fwinit_alloc(&dev, &fw), AGX_OK);
    CHECK_EQ(agx_fwinit_init_data(&dev, &fw), AGX_OK);
    c = fw.res[AGX_FWRES_CFG].va;
    CHECK_EQ(rd32(c, 0x34), 0);
    CHECK_EQ(rd32(c, 0x38), 0);
    CHECK_EQ(rd32(c, 0x30), 1);
    agx_fwinit_free(&dev, &fw);
}

TEST(init_data_config_block_writes_0x40_as_120) {
    agx_dev dev = {.os = &f.os};
    struct agx_fwinit fw = make_fw();
    uint8_t *c;

    fake_os_init(&f);
    CHECK_EQ(agx_fwinit_alloc(&dev, &fw), AGX_OK);
    c = fw.res[AGX_FWRES_CFG].va;
    memset(c, 0xa5, agx_fwinit_cfg.size);
    CHECK_EQ(agx_fwinit_init_data(&dev, &fw), AGX_OK);
    CHECK_EQ(rd32(c, 0x40), 120);
    CHECK_EQ(rd32(c, 0x44), 0xa5a5a5a5u); /* neighbours untouched */
    CHECK_EQ(rd32(c, 0x3c), 0xa5a5a5a5u);
    agx_fwinit_free(&dev, &fw);
}

TEST(init_data_config_block_never_writes_the_cookie) {
    agx_dev dev = {.os = &f.os};
    struct agx_fwinit fw = make_fw();
    uint8_t *c;

    fake_os_init(&f);
    fw.params.cfg = (agx_fwinit_cfg_in){.accel_6b0 = 0xffffffffu, .accel_6b9 = 0xff};
    CHECK_EQ(agx_fwinit_alloc(&dev, &fw), AGX_OK);
    c = fw.res[AGX_FWRES_CFG].va;
    memset(c, 0xa5, agx_fwinit_cfg.size);
    CHECK_EQ(agx_fwinit_init_data(&dev, &fw), AGX_OK);
    CHECK_EQ(count_not(c, 0x1c99, 4, 0xa5), 0); /* +0x1c99..+0x1c9c: host cookie, keepalive words +0x1c3c/+0x1c40 not written either */
    CHECK_EQ(rd32(c, 0x1c3c), 0xa5a5a5a5u);
    CHECK_EQ(rd32(c, 0x1c40), 0xa5a5a5a5u);
    agx_fwinit_free(&dev, &fw);
}

TEST(init_data_config_block_leaves_the_6dc_pair_alone_when_the_input_is_zero) {
    agx_dev dev = {.os = &f.os};
    struct agx_fwinit fw = make_fw();
    uint8_t *c;

    fake_os_init(&f);
    CHECK_EQ(agx_fwinit_alloc(&dev, &fw), AGX_OK);
    c = fw.res[AGX_FWRES_CFG].va;
    memset(c, 0xa5, agx_fwinit_cfg.size);
    CHECK_EQ(agx_fwinit_init_data(&dev, &fw), AGX_OK);
    CHECK_EQ(rd32(c, 0x98), 0xa5a5a5a5u); /* "+0x98 = +0xb0 = accel+0x6dc (if != 0)" */
    CHECK_EQ(rd32(c, 0xb0), 0xa5a5a5a5u);
    agx_fwinit_free(&dev, &fw);
}

TEST(init_data_config_block_stores_its_zero_fields_and_nothing_else) {
    agx_dev dev = {.os = &f.os};
    struct agx_fwinit fw = make_fw();
    uint8_t *c;

    fake_os_init(&f);
    CHECK_EQ(agx_fwinit_alloc(&dev, &fw), AGX_OK);
    c = fw.res[AGX_FWRES_CFG].va;
    memset(c, 0xa5, agx_fwinit_cfg.size);
    CHECK_EQ(agx_fwinit_init_data(&dev, &fw), AGX_OK);
    CHECK_EQ(rd64(c, 0xa0), 0);
    CHECK_EQ(count_not(c, 0xa08, 0x28, 0), 0); /* +0xa08..+0xa2f */
    CHECK_EQ(rd32(c, 0x9cc), 0);
    CHECK_EQ(rd32(c, 0x88), 0xa5a5a5a5u);      /* +0x88: no value in the observation, not written */
    CHECK_EQ(rd32(c, 0xa84), 0xa5a5a5a5u);     /* the ASC perf-state table: not written */
    CHECK_EQ(rd64(c, 0xa30), 0xa5a5a5a5a5a5a5a5ULL);
    CHECK_EQ(count_not(c, 0xb60, agx_fwinit_cfg.size - 0xb60, 0xa5), 0);
    agx_fwinit_free(&dev, &fw);
}

TEST(init_data_without_alloc_is_rejected) {
    agx_dev dev = {.os = &f.os};
    struct agx_fwinit fw = {0};

    fake_os_init(&f);
    CHECK_EQ(agx_fwinit_init_data(&dev, &fw), AGX_EINVAL);
}

/* ---- the region table of the 0x2850 block (table 1 entry 0), plan AU1-3, VR 2 S1 / VR 3 V-1, V-2 [PROVEN layout] ---- */

static uint8_t *blk0(struct agx_fwinit *fw)
{
    return (uint8_t *)fw->res[AGX_FWRES_T1].va + fw->t1_off[0];
}

static unsigned region_off(unsigned i)
{
    return AGX_FWINIT_BLK0_REGION_TABLE + AGX_FWINIT_BLK0_REGION_STRIDE * i;
}

/* the test fixture of plan AU1-3 Step 1 (count 2, length 0x4000): a test value, not the M5 descriptor (that one is below) */
static const agx_fwinit_region test_r17 = {
    .present = 1, .flags = 2, .count = 2, .length = 0x4000, .base = 0x2300000000ULL, .fwva = 0xf80000000ULL, .aux = 0x77,
};

TEST(region_table_geometry_is_60_entries_of_0x28_from_0x640_with_entry_17_at_0x8e8) {
    CHECK_EQ(AGX_FWINIT_BLK0_REGION_TABLE, 0x640);
    CHECK_EQ(AGX_FWINIT_BLK0_REGION_STRIDE, 0x28);
    CHECK_EQ(AGX_FWINIT_BLK0_REGIONS, 60);
    CHECK_EQ(region_off(AGX_FWINIT_BLK0_REGWIN), 0x8e8);
    CHECK_EQ(region_off(AGX_FWINIT_BLK0_REGWIN) + 8, 0x8f0); /* the firmware's register-window base */
    CHECK_EQ(region_off(AGX_FWINIT_BLK0_REGION_NOVA) + 8, 0xcb0);
    CHECK(region_off(AGX_FWINIT_BLK0_REGIONS) <= agx_fwinit_t1[0].size); /* the table ends inside the 0x2850 block */
}

TEST(init_data_writes_a_present_region_with_the_kext_layout) {
    agx_dev dev = {.os = &f.os};
    struct agx_fwinit fw = make_fw();
    const uint8_t *b;

    fake_os_init(&f);
    fw.params.regions[AGX_FWINIT_BLK0_REGWIN] = test_r17;
    CHECK_EQ(agx_fwinit_alloc(&dev, &fw), AGX_OK);
    CHECK_EQ(fw.params.regions[AGX_FWINIT_BLK0_REGWIN].fwva, 0xf80000000ULL); /* alloc keeps the caller's regions */
    CHECK_EQ(agx_fwinit_init_data(&dev, &fw), AGX_OK);
    b = blk0(&fw);
    CHECK_EQ(rd64(b, 0x8e8), 0x2300000000ULL); /* +0x00 base */
    CHECK_EQ(rd64(b, 0x8f0), 0xf80000000ULL);  /* +0x08 FW VA of the host mapping */
    CHECK_EQ(rd32(b, 0x8f8), 0x8000);          /* +0x10 count * length */
    CHECK_EQ(rd32(b, 0x8fc), 0x4000);          /* +0x14 length */
    CHECK_EQ(rd64(b, 0x900), 0x77);            /* +0x18 aux (descriptor +0x210) */
    CHECK_EQ(rd32(b, 0x908), 2);               /* +0x20 flags & 2 */
    agx_fwinit_free(&dev, &fw);

    /* flags 3: bit 0 says "absent mapping", so +0x08 is 0; +0x20 keeps flags & 2 */
    fw = make_fw();
    fw.params.regions[AGX_FWINIT_BLK0_REGWIN] = test_r17;
    fw.params.regions[AGX_FWINIT_BLK0_REGWIN].flags = 3;
    CHECK_EQ(agx_fwinit_alloc(&dev, &fw), AGX_OK);
    CHECK_EQ(agx_fwinit_init_data(&dev, &fw), AGX_OK);
    b = blk0(&fw);
    CHECK_EQ(rd64(b, 0x8e8), 0x2300000000ULL);
    CHECK_EQ(rd64(b, 0x8f0), 0);
    CHECK_EQ(rd32(b, 0x8f8), 0x8000);
    CHECK_EQ(rd32(b, 0x908), 2);
    agx_fwinit_free(&dev, &fw);

    /* base 0 or length 0 also force +0x08 to 0; flags without bit 1 store +0x20 = 0 */
    fw = make_fw();
    fw.params.regions[3] = (agx_fwinit_region){.present = 1, .flags = 0x5, .count = 1, .length = 0x100, .base = 0, .fwva = 0x1234000, .aux = 1};
    fw.params.regions[4] = (agx_fwinit_region){.present = 1, .flags = 0x4, .count = 3, .length = 0, .base = 0x99000, .fwva = 0x1238000, .aux = 2};
    CHECK_EQ(agx_fwinit_alloc(&dev, &fw), AGX_OK);
    CHECK_EQ(agx_fwinit_init_data(&dev, &fw), AGX_OK);
    b = blk0(&fw);
    CHECK_EQ(rd64(b, region_off(3) + 0x08), 0);
    CHECK_EQ(rd32(b, region_off(3) + 0x10), 0x100);
    CHECK_EQ(rd32(b, region_off(3) + 0x20), 0);
    CHECK_EQ(rd64(b, region_off(3) + 0x18), 1);
    CHECK_EQ(rd64(b, region_off(4) + 0x00), 0x99000);
    CHECK_EQ(rd64(b, region_off(4) + 0x08), 0);
    CHECK_EQ(rd32(b, region_off(4) + 0x10), 0);
    CHECK_EQ(rd32(b, region_off(4) + 0x20), 0);
    agx_fwinit_free(&dev, &fw);
}

TEST(init_data_region_41_never_gets_a_fw_va) {
    agx_dev dev = {.os = &f.os};
    struct agx_fwinit fw = make_fw();
    const uint8_t *b;

    fake_os_init(&f);
    fw.params.regions[AGX_FWINIT_BLK0_REGION_NOVA] = test_r17;
    fw.params.regions[AGX_FWINIT_BLK0_REGION_NOVA - 1] = test_r17; /* the neighbours do get theirs */
    fw.params.regions[AGX_FWINIT_BLK0_REGION_NOVA + 1] = test_r17;
    CHECK_EQ(agx_fwinit_alloc(&dev, &fw), AGX_OK);
    CHECK_EQ(agx_fwinit_init_data(&dev, &fw), AGX_OK);
    b = blk0(&fw);
    CHECK_EQ(rd64(b, 0xca8), 0x2300000000ULL); /* entry 41 is written ... */
    CHECK_EQ(rd64(b, 0xcb0), 0);              /* ... except its +0x08 (ba6f80:458) */
    CHECK_EQ(rd32(b, 0xcb8), 0x8000);
    CHECK_EQ(rd32(b, 0xcc8), 2);
    CHECK_EQ(rd64(b, region_off(40) + 8), 0xf80000000ULL);
    CHECK_EQ(rd64(b, region_off(42) + 8), 0xf80000000ULL);
    agx_fwinit_free(&dev, &fw);
}

TEST(init_data_leaves_absent_regions_zero) {
    agx_dev dev = {.os = &f.os};
    struct agx_fwinit fw = make_fw();
    uint8_t *b;

    fake_os_init(&f);
    fw.params.regions[AGX_FWINIT_BLK0_REGWIN] = test_r17;
    fw.params.regions[59] = test_r17;
    fw.params.regions[5] = test_r17;
    fw.params.regions[5].present = 0; /* values without present: absent */
    CHECK_EQ(agx_fwinit_alloc(&dev, &fw), AGX_OK);
    b = blk0(&fw);
    memset(b + AGX_FWINIT_BLK0_REGION_TABLE, 0xa5, AGX_FWINIT_BLK0_REGION_STRIDE * AGX_FWINIT_BLK0_REGIONS); /* stale table */
    CHECK_EQ(agx_fwinit_init_data(&dev, &fw), AGX_OK);
    for (unsigned i = 0; i < AGX_FWINIT_BLK0_REGIONS; i++) {
        if (i == AGX_FWINIT_BLK0_REGWIN || i == 59)
            continue;
        CHECK_EQ(count_not(b, region_off(i), 0x24, 0), 0); /* every field of an absent entry is 0 */
    }
    CHECK_EQ(rd64(b, region_off(59) + 8), 0xf80000000ULL);
    CHECK_EQ(rd64(b, 0x8f0), 0xf80000000ULL);
    agx_fwinit_free(&dev, &fw);

    /* no region at all (what the glue supplies today): the whole table reads 0, +0x8f0 included */
    fw = make_fw();
    CHECK_EQ(agx_fwinit_alloc(&dev, &fw), AGX_OK);
    CHECK_EQ(agx_fwinit_init_data(&dev, &fw), AGX_OK);
    b = blk0(&fw);
    for (unsigned i = 0; i < AGX_FWINIT_BLK0_REGIONS; i++)
        CHECK_EQ(count_not(b, region_off(i), 0x24, 0), 0);
    agx_fwinit_free(&dev, &fw);
}

TEST(regwin_check_is_unresolved_without_region_17) {
    agx_dev dev = {.os = &f.os};
    struct agx_fwinit fw = make_fw();
    static const struct { const char *why; agx_fwinit_region r; } closed[] = {
        {"absent", {0}},
        {"present, no fw va", {.present = 1, .flags = 2, .count = 1, .length = 0x4000, .base = 0x2300000000ULL}},
        {"flags bit 0", {.present = 1, .flags = 3, .count = 1, .length = 0x4000, .base = 0x2300000000ULL, .fwva = 0xf80000000ULL}},
        {"base 0", {.present = 1, .flags = 2, .count = 1, .length = 0x4000, .fwva = 0xf80000000ULL}},
        {"length 0", {.present = 1, .flags = 2, .count = 1, .base = 0x2300000000ULL, .fwva = 0xf80000000ULL}},
        {"values without present", {.flags = 2, .count = 1, .length = 0x4000, .base = 0x2300000000ULL, .fwva = 0xf80000000ULL}},
    };

    fake_os_init(&f);
    CHECK_EQ(agx_fwinit_regwin_check(NULL), AGX_EINVAL);
    fw.params.regions[AGX_FWINIT_BLK0_REGWIN] = test_r17;
    CHECK_EQ(agx_fwinit_regwin_check(&fw), AGX_EINVAL); /* before agx_fwinit_alloc */
    CHECK_EQ(agx_fwinit_alloc(&dev, &fw), AGX_OK);
    for (size_t k = 0; k < sizeof closed / sizeof closed[0]; k++) {
        fw.params.regions[AGX_FWINIT_BLK0_REGWIN] = closed[k].r;
        if (agx_fwinit_regwin_check(&fw) != AGX_EUNRESOLVED)
            printf("    case: %s\n", closed[k].why);
        CHECK_EQ(agx_fwinit_regwin_check(&fw), AGX_EUNRESOLVED);
    }
    /* another region with a VA does not open the gate: only entry 17 is the window */
    fw.params.regions[AGX_FWINIT_BLK0_REGWIN] = (agx_fwinit_region){0};
    fw.params.regions[AGX_FWINIT_BLK0_REGWIN - 1] = test_r17;
    fw.params.regions[AGX_FWINIT_BLK0_REGWIN + 1] = test_r17;
    CHECK_EQ(agx_fwinit_regwin_check(&fw), AGX_EUNRESOLVED);
    agx_fwinit_free(&dev, &fw);
}

TEST(regwin_check_accepts_region_17_with_a_va) {
    agx_dev dev = {.os = &f.os};
    struct agx_fwinit fw = make_fw();

    fake_os_init(&f);
    fw.params.regions[AGX_FWINIT_BLK0_REGWIN] = test_r17;
    CHECK_EQ(agx_fwinit_alloc(&dev, &fw), AGX_OK);
    CHECK_EQ(agx_fwinit_regwin_check(&fw), AGX_OK);
    CHECK_EQ(agx_fwinit_init_data(&dev, &fw), AGX_OK);
    CHECK_EQ(agx_fwinit_regwin_check(&fw), AGX_OK);
    CHECK_EQ(rd64(blk0(&fw), 0x8f0), 0xf80000000ULL); /* the gate and the layout rule agree on +0x8f0 */
    agx_fwinit_free(&dev, &fw);
}

/* final-review-2 N-2 option (a): the params-only pre-check applies the same rule as agx_fwinit_regwin_check but needs no allocation, so
 * agx_bringup_run can evaluate it before agx_power_on. It reads the params only, takes no os and allocates nothing; after the
 * allocation it agrees with agx_fwinit_regwin_check on every case. */
TEST(regwin_precheck_applies_the_same_rule_on_the_params_before_any_allocation) {
    agx_dev dev = {.os = &f.os};
    struct agx_fwinit fw = make_fw();
    static const struct { const char *why; agx_fwinit_region r; } closed[] = {
        {"absent", {0}},
        {"present, no fw va", {.present = 1, .flags = 2, .count = 1, .length = 0x4000, .base = 0x2300000000ULL}},
        {"flags bit 0", {.present = 1, .flags = 3, .count = 1, .length = 0x4000, .base = 0x2300000000ULL, .fwva = 0xf80000000ULL}},
        {"base 0", {.present = 1, .flags = 2, .count = 1, .length = 0x4000, .fwva = 0xf80000000ULL}},
        {"length 0", {.present = 1, .flags = 2, .count = 1, .base = 0x2300000000ULL, .fwva = 0xf80000000ULL}},
        {"values without present", {.flags = 2, .count = 1, .length = 0x4000, .base = 0x2300000000ULL, .fwva = 0xf80000000ULL}},
    };

    fake_os_init(&f);
    CHECK_EQ(agx_fwinit_regwin_precheck(NULL), AGX_EINVAL);
    /* before agx_fwinit_alloc: no buffer exists, the pre-check still decides (agx_fwinit_regwin_check refuses with EINVAL here) */
    CHECK_EQ(agx_fwinit_regwin_precheck(&fw.params), AGX_EUNRESOLVED);
    fw.params.regions[AGX_FWINIT_BLK0_REGWIN] = test_r17;
    CHECK_EQ(agx_fwinit_regwin_precheck(&fw.params), AGX_OK);
    CHECK(fw.res[AGX_FWRES_T1].va == NULL);
    CHECK_EQ(f.live_allocs, 0);
    for (size_t k = 0; k < sizeof closed / sizeof closed[0]; k++) {
        fw.params.regions[AGX_FWINIT_BLK0_REGWIN] = closed[k].r;
        if (agx_fwinit_regwin_precheck(&fw.params) != AGX_EUNRESOLVED)
            printf("    case: %s\n", closed[k].why);
        CHECK_EQ(agx_fwinit_regwin_precheck(&fw.params), AGX_EUNRESOLVED);
    }
    /* only entry 17 is the window */
    fw.params.regions[AGX_FWINIT_BLK0_REGWIN] = (agx_fwinit_region){0};
    fw.params.regions[AGX_FWINIT_BLK0_REGWIN - 1] = test_r17;
    fw.params.regions[AGX_FWINIT_BLK0_REGWIN + 1] = test_r17;
    CHECK_EQ(agx_fwinit_regwin_precheck(&fw.params), AGX_EUNRESOLVED);
    CHECK_EQ(f.nwrites, 0);
    /* after the allocation both gates give the same answer for every case */
    CHECK_EQ(agx_fwinit_alloc(&dev, &fw), AGX_OK);
    for (size_t k = 0; k < sizeof closed / sizeof closed[0]; k++) {
        fw.params.regions[AGX_FWINIT_BLK0_REGWIN] = closed[k].r;
        CHECK_EQ(agx_fwinit_regwin_precheck(&fw.params), agx_fwinit_regwin_check(&fw));
    }
    fw.params.regions[AGX_FWINIT_BLK0_REGWIN] = test_r17;
    CHECK_EQ(agx_fwinit_regwin_precheck(&fw.params), AGX_OK);
    CHECK_EQ(agx_fwinit_regwin_check(&fw), AGX_OK);
    agx_fwinit_free(&dev, &fw);
}

/* Plan amendment unk-Q1-r2 / design round 2 A.1 [PROVEN]: region 17 on the M5 = {present, flags 2, count 1, length 0x21500,
 * base 0x2300000000, aux 0}; the fwva stays a glue input (here a test VA). */
TEST(init_data_and_regwin_check_take_the_m5_region_17_values) {
    agx_dev dev = {.os = &f.os};
    struct agx_fwinit fw = make_fw();
    const uint8_t *b;

    fake_os_init(&f);
    fw.params.regions[AGX_FWINIT_BLK0_REGWIN] = (agx_fwinit_region){
        .present = 1, .flags = 2, .count = 1, .length = 0x21500, .base = 0x2300000000ULL, .fwva = 0xf80000000ULL, .aux = 0,
    };
    CHECK_EQ(agx_fwinit_alloc(&dev, &fw), AGX_OK);
    CHECK_EQ(agx_fwinit_init_data(&dev, &fw), AGX_OK);
    b = blk0(&fw);
    CHECK_EQ(rd64(b, 0x8e8), 0x2300000000ULL);
    CHECK_EQ(rd64(b, 0x8f0), 0xf80000000ULL);
    CHECK_EQ(rd32(b, 0x8f8), 0x21500);
    CHECK_EQ(rd32(b, 0x8fc), 0x21500);
    CHECK_EQ(rd64(b, 0x900), 0);
    CHECK_EQ(rd32(b, 0x908), 2);
    CHECK_EQ(agx_fwinit_regwin_check(&fw), AGX_OK);
    agx_fwinit_free(&dev, &fw);
}

/* ---- plan AU2-5: region 17 M5 descriptor and the 0x2728 pin (U-13, U-14) ---- */

TEST(region17_m5_descriptor_matches_the_kext) {
    agx_dev dev = {.os = &f.os};
    struct agx_fwinit fw = make_fw();
    agx_fwinit_region r;
    const uint8_t *b;

    fake_os_init(&f);
    CHECK_EQ(AGX_FWINIT_REGWIN_TYPE, 0x11);
    CHECK_EQ(agx_fwinit_region17(0x2300000000ULL, 0xf80000000ULL, &r), AGX_OK);
    CHECK(r.present);
    CHECK_EQ(r.flags, 2);
    CHECK_EQ(r.count, 1);
    CHECK_EQ(r.length, 0x21500);
    CHECK_EQ(r.base, 0x2300000000ULL);
    CHECK_EQ(r.fwva, 0xf80000000ULL);
    CHECK_EQ(r.aux, 0);
    fw.params.regions[AGX_FWINIT_BLK0_REGWIN] = r;
    CHECK_EQ(agx_fwinit_alloc(&dev, &fw), AGX_OK);
    CHECK_EQ(agx_fwinit_init_data(&dev, &fw), AGX_OK);
    b = blk0(&fw);
    CHECK_EQ(rd64(b, 0x8e8), 0x2300000000ULL);
    CHECK_EQ(rd64(b, 0x8f0), 0xf80000000ULL);
    CHECK_EQ(rd32(b, 0x8f8), 0x21500);
    CHECK_EQ(rd32(b, 0x8fc), 0x21500);
    CHECK_EQ(rd64(b, 0x900), 0);
    CHECK_EQ(rd32(b, 0x908), 2);
    agx_fwinit_free(&dev, &fw);
}

TEST(region17_rejects_zero_base_or_fwva) {
    agx_fwinit_region r;

    memset(&r, 0xa5, sizeof r);
    CHECK_EQ(agx_fwinit_region17(0, 0xf80000000ULL, &r), AGX_EINVAL);
    CHECK_EQ(agx_fwinit_region17(0x2300000000ULL, 0, &r), AGX_EINVAL);
    CHECK_EQ(agx_fwinit_region17(0x2300000000ULL, 0xf80000000ULL, NULL), AGX_EINVAL);
    CHECK_EQ(((const uint8_t *)&r)[0], 0xa5); /* out untouched on error */
}

TEST(regwin_check_accepts_the_m5_region_17) {
    agx_dev dev = {.os = &f.os};
    struct agx_fwinit fw = make_fw();

    fake_os_init(&f);
    CHECK_EQ(agx_fwinit_region17(0x2300000000ULL, 0xf80000000ULL, &fw.params.regions[AGX_FWINIT_BLK0_REGWIN]), AGX_OK);
    CHECK_EQ(agx_fwinit_alloc(&dev, &fw), AGX_OK);
    CHECK_EQ(agx_fwinit_regwin_check(&fw), AGX_OK);
    agx_fwinit_free(&dev, &fw);
}

TEST(init_data_writes_0x2728_as_zero) {
    agx_dev dev = {.os = &f.os};
    struct agx_fwinit fw = make_fw();
    uint8_t *b;

    fake_os_init(&f);
    CHECK_EQ(agx_fwinit_alloc(&dev, &fw), AGX_OK);
    b = (uint8_t *)blk0(&fw);
    memset(b, 0xa5, 0x2850);
    CHECK_EQ(agx_fwinit_init_data(&dev, &fw), AGX_OK);
    CHECK_EQ(AGX_FWINIT_BLK0_GATE_2728, 0x2728);
    CHECK_EQ(rd32(b, AGX_FWINIT_BLK0_GATE_2728), 0);
    agx_fwinit_free(&dev, &fw);
}

/* ---- e730 / 0x780 cross pointers, init words and flag +0x4, plan AU1-6 (VR 3 V-4, kext <kext address>, :525-529 [PROVEN]) ---- */

static uint8_t *t2_entry(struct agx_fwinit *fw, unsigned e) { return (uint8_t *)fw->res[AGX_FWRES_T2].va + fw->t2_off[e]; }

TEST(init_data_writes_the_e730_and_780_cross_pointers) {
    agx_dev dev = {.os = &f.os};
    struct agx_fwinit fw = make_fw();
    uint8_t *e730, *e780;
    uint64_t fwva13, fwva14;

    fake_os_init(&f);
    CHECK_EQ(agx_fwinit_alloc(&dev, &fw), AGX_OK);
    e730 = t2_entry(&fw, 13);
    e780 = t2_entry(&fw, 14);
    memset(e730, 0xa5, 0xe730);
    memset(e780, 0xa5, 0x780);
    CHECK_EQ(agx_fwinit_init_data(&dev, &fw), AGX_OK);
    fwva13 = fw.res[AGX_FWRES_T2].fwva + fw.t2_off[13];
    fwva14 = fw.res[AGX_FWRES_T2].fwva + fw.t2_off[14];
    CHECK_EQ(rd32(e730, 0x8), 0);
    CHECK_EQ(rd32(e730, 0xe714), 1);
    CHECK_EQ(rd32(e730, 0xe71c), 0);
    CHECK_EQ(rd64(e730, 0xe720), fwva14 + 0x774);
    CHECK_EQ(rd32(e780, 0x774), 1);
    CHECK_EQ(rd64(e780, 0x778), fwva13 + 0xe71c);
    CHECK(rd64(e730, 0xe720) != 0);
    CHECK(rd64(e780, 0x778) != 0);
    agx_fwinit_free(&dev, &fw);
}

TEST(init_data_sets_flag_word_4_and_keeps_flag_word_0_zero) {
    agx_dev dev = {.os = &f.os};
    struct agx_fwinit fw = make_fw();
    unsigned ents[2] = {AGX_FWINIT_T2_FLAGS_ROLE0, AGX_FWINIT_T2_FLAGS_ROLE1};

    fake_os_init(&f);
    CHECK_EQ(agx_fwinit_alloc(&dev, &fw), AGX_OK);
    for (int i = 0; i < 2; i++)
        memset(t2_entry(&fw, ents[i]) + 0x4, 0xa5, 4); /* words 0 and +0x10 keep the allocator's zero fill */
    CHECK_EQ(agx_fwinit_init_data(&dev, &fw), AGX_OK);
    for (int i = 0; i < 2; i++) {
        uint8_t *fl = t2_entry(&fw, ents[i]);

        CHECK_EQ(rd32(fl, 0x0), 0); /* trace enable word (fw 306c:8) */
        CHECK_EQ(rd32(fl, 0x4), 1);
        CHECK_EQ(rd32(fl, 0x10), 0); /* power-off word */
    }
    agx_fwinit_free(&dev, &fw);
}

/* ---- the PROVEN constants of the 0x2850 block, plan AU1-4 (VR 2 S1 Table A, design round 1 A.4 [PROVEN, instruction-checked]) ---- */

static const struct { unsigned off; unsigned width; uint64_t v; } blk0_consts[] = {
    {0x0000, 8, 0x6f00000000ULL},        /* S1 1.01, rodata <kext address> */
    {0x0008, 8, 0xffc00000ULL},          /* 1.02, rodata <kext address> */
    {0x0010, 8, 0x1000000000ULL},        /* 1.03 */
    {0x0018, 8, 0x1000000000ULL},        /* 1.04 */
    {0x0020, 8, 0x2ffffff8000ULL},       /* 1.05 */
    {0x0028, 8, 0xfffffc2181400000ULL},  /* 1.06, identity convert of 0xfffffc2181400000 */
    {0x0fcc, 8, 0},                      /* 1.10, rodata <kext address> = 0 */
    {0x0fd4, 8, 0x100000000ULL},         /* 1.11, rodata <kext address> */
    {0x0fe4, 4, 1},                      /* 1.16 */
    {0x0fec, 4, 24000},                  /* 2.04, mov w8,#0x5dc0 */
    {0x0ffc, 4, 1},                      /* 2.30 */
    {0x1000, 8, 0x100000001ULL},         /* 2.06 */
    {0x1020, 4, 0x1f},                   /* 2.07 */
    {0x104c, 8, 0x100000000ULL},         /* 2.14, rodata <kext address> */
    {0x1054, 8, 1},                      /* 2.15, rodata <kext address> */
    {0x2694, 4, 1},                      /* 2.55 */
    {0x26bc, 4, 1},                      /* 2.62 */
    {0x26c8, 8, 0x100000001ULL},         /* 2.76 */
    {0x26d8, 8, 0xffffffffffffffffULL},  /* 2.63 */
    {0x26e0, 8, 0xffffffffffffffffULL},  /* 2.64 */
    {0x26e8, 8, 0xffffffffffffffffULL},  /* 2.65 */
    {0x26f0, 8, 0xffffffffffffffffULL},  /* 2.67 */
    {0x26f8, 8, 0xffffffffffffffffULL},  /* 2.68 */
    {0x2700, 8, 0xffffffffffffffffULL},  /* 2.66 */
    {0x271c, 4, 0x96},                   /* 2.12 */
    {0x27e8, 4, 1},                      /* 2.78 */
    {0x2818, 8, 1},                      /* 2.80, rodata <kext address> */
};

static uint64_t rdw(const uint8_t *b, unsigned off, unsigned width)
{
    return width == 8 ? rd64(b, off) : rd32(b, off);
}

TEST(init_data_writes_the_0x2850_constants) {
    agx_dev dev = {.os = &f.os};
    struct agx_fwinit fw = make_fw();
    const uint8_t *b;

    fake_os_init(&f);
    CHECK_EQ(agx_fwinit_alloc(&dev, &fw), AGX_OK);
    CHECK_EQ(agx_fwinit_init_data(&dev, &fw), AGX_OK);
    b = blk0(&fw);
    for (size_t i = 0; i < sizeof blk0_consts / sizeof blk0_consts[0]; i++)
        CHECK_EQ(rdw(b, blk0_consts[i].off, blk0_consts[i].width), blk0_consts[i].v);
    /* the literals once more, spelled out as the plan states them */
    CHECK_EQ(rd64(b, 0x0000), 0x6f00000000ULL);
    CHECK_EQ(rd64(b, 0x0008), 0xffc00000ULL);
    CHECK_EQ(rd64(b, 0x0020), 0x2ffffff8000ULL);
    CHECK_EQ(rd64(b, 0x0028), 0xfffffc2181400000ULL);
    CHECK_EQ(rd32(b, 0x0fec), 24000);
    CHECK_EQ(rd32(b, 0x271c), 0x96);
    agx_fwinit_free(&dev, &fw);
}

/* groups-hang-report.md: the core-configuration knob (agx_fwinit.h core_cfg). Off = nothing written; COUNT / MASK / CRE each write only their words. */
TEST(core_cfg_m5_pro_is_20_cores_mask_0xfffff) {
    uint32_t n = 0;
    uint64_t m[2] = {1, 1};

    CHECK_EQ(agx_fwinit_core_cfg(2, 10, &n, m), AGX_OK);
    CHECK_EQ(n, 20);
    CHECK_EQ(m[0], 0xfffffULL);
    CHECK_EQ(m[1], 0);
    CHECK_EQ(agx_fwinit_core_cfg(2, 64, &n, m), AGX_OK); /* 128 cores: both words full */
    CHECK_EQ(m[0], ~0ULL);
    CHECK_EQ(m[1], ~0ULL);
    CHECK_EQ(agx_fwinit_core_cfg(0, 10, &n, m), AGX_EINVAL);
    CHECK_EQ(agx_fwinit_core_cfg(3, 64, &n, m), AGX_EINVAL);
    CHECK_EQ(agx_fwinit_core_cfg(2, 10, NULL, m), AGX_EINVAL);
}

TEST(core_cfg_writes_only_its_words) {
    agx_dev dev = {.os = &f.os};
    struct agx_fwinit fw;
    const uint8_t *b;

    for (unsigned bits = 0; bits < 8; bits++) {
        fw = make_fw();
        fake_os_init(&f);
        fw.params.core_cfg = bits;
        CHECK_EQ(agx_fwinit_core_cfg(2, 10, &fw.params.ncores, fw.params.core_mask), AGX_OK);
        CHECK_EQ(agx_fwinit_alloc(&dev, &fw), AGX_OK);
        CHECK_EQ(agx_fwinit_init_data(&dev, &fw), AGX_OK);
        b = blk0(&fw);
        CHECK_EQ(rd32(b, 0x10dc), (bits & AGX_FWINIT_CORECFG_COUNT) ? 20u : 0u);
        CHECK_EQ(rd32(b, 0x268c), (bits & AGX_FWINIT_CORECFG_COUNT) ? 20u : 0u);
        CHECK_EQ(rd64(b, 0x267c), (bits & AGX_FWINIT_CORECFG_MASK) ? 0xfffffULL : 0);
        CHECK_EQ(rd64(b, 0x2684), 0);
        CHECK_EQ(rd32(b, 0x26c0), (bits & AGX_FWINIT_CORECFG_CRE) ? 1u : 0u);
        CHECK_EQ(rd32(b, 0x26c4), 0);
        CHECK_EQ(rd32(b, 0x26bc), 1); /* the constant row next to it is untouched */
        CHECK_EQ(rd64(b, 0x26c8), 0x100000001ULL);
        agx_fwinit_free(&dev, &fw);
    }
}

/* The 0x2850 block is no longer all zero (design round 1 A.4), but every byte outside the constants above and the region table is
 * still 0: the builder zero-fills the block first, so stale bytes and every accelerator- or object-sourced row (the UNRESOLVED
 * inputs of S1 section 7) read 0. The region table is absent here (the glue supplies none). */
TEST(init_data_0x2850_has_nothing_else) {
    agx_dev dev = {.os = &f.os};
    struct agx_fwinit fw = make_fw();
    uint8_t *b;
    uint8_t seen[0x2850];

    fake_os_init(&f);
    CHECK_EQ(agx_fwinit_alloc(&dev, &fw), AGX_OK);
    b = blk0(&fw);
    memset(b, 0xa5, agx_fwinit_t1[0].size); /* stale block */
    CHECK_EQ(agx_fwinit_init_data(&dev, &fw), AGX_OK);
    memset(seen, 0, sizeof seen);
    for (size_t i = 0; i < sizeof blk0_consts / sizeof blk0_consts[0]; i++)
        for (unsigned k = 0; k < blk0_consts[i].width; k++)
            seen[blk0_consts[i].off + k] = 1;
    for (unsigned o = 0; o < agx_fwinit_t1[0].size; o++) {
        if (seen[o])
            continue;
        if (b[o] != 0) {
            CHECK_EQ(o, 0xffffffffu); /* names the first stray offset in the failure line */
            break;
        }
    }
    /* with region 17 supplied only the 0x28-byte entry 17 may differ from the all-zero rest */
    fw.params.regions[AGX_FWINIT_BLK0_REGWIN] = test_r17;
    memset(b, 0xa5, agx_fwinit_t1[0].size);
    CHECK_EQ(agx_fwinit_init_data(&dev, &fw), AGX_OK);
    for (unsigned o = 0; o < agx_fwinit_t1[0].size; o++) {
        if (seen[o] || (o >= region_off(AGX_FWINIT_BLK0_REGWIN) && o < region_off(AGX_FWINIT_BLK0_REGWIN) + 0x28))
            continue;
        if (b[o] != 0) {
            CHECK_EQ(o, 0xffffffffu);
            break;
        }
    }
    CHECK_EQ(rd64(b, 0x8f0), test_r17.fwva); /* the constants did not wipe the region table */
    CHECK_EQ(rd64(b, 0x0000), 0x6f00000000ULL);
    agx_fwinit_free(&dev, &fw);
}

TEST(prepare_boot_writes_the_first_zeroed_record_and_advances_the_cursor) {
    agx_dev dev = {.os = &f.os};
    struct agx_fwinit fw = make_fw();
    uint8_t *rec;

    fake_os_init(&f);
    CHECK_EQ(agx_fwinit_alloc(&dev, &fw), AGX_OK);
    rec = fw.res[AGX_FWRES_RECORD].va;
    for (int i = 0; i < 0x20; i++)
        rec[i] = 0x5a; /* stale bytes the record write must clear */
    CHECK_EQ(agx_fwinit_prepare_boot(&dev, &fw), AGX_OK);
    CHECK_EQ(fw.record_cursor, 0x18);
    for (int i = 0; i < 0x18; i++)
        CHECK_EQ(rec[i], 0);
    CHECK_EQ(rec[0x18], 0x5a); /* beyond the first record nothing is touched */
    agx_fwinit_free(&dev, &fw);
}

TEST(flag_region_points_at_table_2_entry_15_and_is_null_before_alloc) {
    agx_dev dev = {.os = &f.os};
    struct agx_fwinit fw = make_fw();

    fake_os_init(&f);
    CHECK(agx_fwinit_flag_region(&fw) == NULL);
    CHECK_EQ(agx_fwinit_alloc(&dev, &fw), AGX_OK);
    CHECK(agx_fwinit_flag_region(&fw) == (const uint8_t *)fw.res[AGX_FWRES_T2].va + 0xf200);
    agx_fwinit_free(&dev, &fw);
}

TEST(pio_regions_match_kb_rows) {
    CHECK_EQ(sizeof agx_fw_pio_regions / sizeof agx_fw_pio_regions[0], 20);
    /* region 0x11 is the register window itself: inert here; region 0x35 (G + 0x23d00, 0x200) is supplied since gpu-real-recover-17 (GFX1 recovery reads +0x160) */
    CHECK_EQ(agx_fw_pio_regions[0].type, 0x11);
    CHECK_EQ(agx_fw_pio_regions[0].size, 0);
    CHECK_EQ(agx_fw_pio_regions[1].type, 0x35);
    CHECK_EQ(agx_fw_pio_regions[1].size, 0x200);
    /* form A */
    CHECK_EQ(agx_fw_pio_regions[2].type, 0x1f);
    CHECK_EQ(agx_fw_pio_regions[2].base, 0xd04000);
    CHECK_EQ(agx_fw_pio_regions[2].size, 0x8000);
    CHECK_EQ(agx_fw_pio_regions[9].type, 0x28);
    CHECK_EQ(agx_fw_pio_regions[9].base, 0xe00000);
    CHECK_EQ(agx_fw_pio_regions[11].type, 0x30);
    CHECK_EQ(agx_fw_pio_regions[11].size, 0x58);
    /* unused on G17X */
    CHECK_EQ(agx_fw_pio_regions[12].base, 0xffffffff);
    CHECK_EQ(agx_fw_pio_regions[18].type, 0x3b);
    /* form B with a real base */
    CHECK_EQ(agx_fw_pio_regions[19].type, 0x32);
    CHECK_EQ(agx_fw_pio_regions[19].base, 0xd24000);
    CHECK_EQ(agx_fw_pio_regions[19].size, 0x100);
}

/* Comment contract (review T5 fix 1): the header text is the spec readers trust, so pin the corrected statements. */
static char *read_core_file(const char *name) {
    static char buf[65536];
    char path[512];
    FILE *f;
    size_t n;

    snprintf(path, sizeof path, "%s/%s", AGX_CORE_DIR, name);
    f = fopen(path, "rb");
    if (!f) {
        snprintf(path, sizeof path, "%s/%s", AGX_SHARED_DIR, name);
        f = fopen(path, "rb");
    }
    if (!f) return NULL;
    n = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    buf[n] = 0;
    return buf;
}

TEST(header_contract_names_the_m5_pro_class_and_the_hwqs) {
    char *t = read_core_file("agx_fwinit.h");

    CHECK(t != NULL);
    if (!t) return;
    CHECK(strstr(t, "is in no observation line") == NULL);
    CHECK(strstr(t, "0x18 (g17s) INFERRED medium-high") != NULL);
    CHECK(strstr(t, "HWQ-A1") != NULL);
    CHECK(strstr(t, "HWQ-A2") != NULL);
}

/* ---- AU3-2: 0xe730 +0x4ac0/+0x4ac8 MemDesc ring fields ---- */
TEST(fwinit_e730_memdesc_fields) {
    uint8_t blk[0xe730];
    uint64_t q;

    memset(blk, 0xa5, sizeof blk);
    agx_fwinit_e730_memdesc(blk, 0xf00040000ull);
    memcpy(&q, blk + 0x4ac0, 8);
    CHECK_EQ(q, 0xf00040000ull);
    memcpy(&q, blk + 0x4ac8, 8);
    CHECK_EQ(q, 0xf00040040ull);
    memcpy(&q, blk + 0x4ad0, 8);
    CHECK_EQ(q, 0);
    CHECK_EQ(blk[0x4ae0] | blk[0x4ae1] | blk[0x4ae2] | blk[0x4ae3], 0);
    CHECK_EQ(blk[0x4af0] | blk[0x4af1] | blk[0x4af2] | blk[0x4af3], 0);
    for (unsigned i = 0; i < sizeof blk; i++) {
        int mine = (i >= 0x4ac0 && i < 0x4ad8) || (i >= 0x4ae0 && i < 0x4ae4) || (i >= 0x4af0 && i < 0x4af4);
        if (!mine)
            CHECK_EQ(blk[i], 0xa5);
    }
}

TEST(fwinit_e730_memdesc_zero_ring) {
    uint8_t blk[0xe730];
    uint64_t q;

    memset(blk, 0xa5, sizeof blk);
    agx_fwinit_e730_memdesc(blk, 0);
    memcpy(&q, blk + 0x4ac0, 8);
    CHECK_EQ(q, 0);
    memcpy(&q, blk + 0x4ac8, 8);
    CHECK_EQ(q, 0);
    CHECK_EQ(blk[0x4ad0], 0);
}

/* ---- plan AU3-6: 0x2850 Table D (F-10a-D) ---- */

static uint8_t td_blk[0x2850];
static uint32_t td_f32bits(float x) { uint32_t u; memcpy(&u, &x, 4); return u; }
static void td_fill(void) { memset(td_blk, 0xa5, sizeof td_blk); }

TEST(init_data_keeps_table_d_no_writer_and_pointer_rows_zero) {
    agx_dev dev = {.os = &f.os};
    struct agx_fwinit fw = make_fw();
    const uint8_t *b;
    static const unsigned offs[] = {AGX_FWINIT_BLK0_TD_D1, AGX_FWINIT_BLK0_TD_D7A, AGX_FWINIT_BLK0_TD_D7B,
                                    AGX_FWINIT_BLK0_PTR_30, AGX_FWINIT_BLK0_PTR_10CC, AGX_FWINIT_BLK0_PTR_FA8};

    CHECK_EQ(AGX_FWINIT_BLK0_TD_D1, 0x1038u);
    CHECK_EQ(AGX_FWINIT_BLK0_TD_D7A, 0x2674u);
    CHECK_EQ(AGX_FWINIT_BLK0_TD_D7B, 0x280cu);
    CHECK_EQ(AGX_FWINIT_BLK0_PTR_30, 0x30u);
    CHECK_EQ(AGX_FWINIT_BLK0_PTR_10CC, 0x10ccu);
    CHECK_EQ(AGX_FWINIT_BLK0_PTR_FA8, 0xfa8u);
    fake_os_init(&f);
    CHECK_EQ(agx_fwinit_alloc(&dev, &fw), AGX_OK);
    b = blk0(&fw);
    memset((void *)b, 0xa5, agx_fwinit_t1[0].size);
    CHECK_EQ(agx_fwinit_init_data(&dev, &fw), AGX_OK);
    for (unsigned i = 0; i < sizeof offs / sizeof offs[0]; i++)
        CHECK_EQ(rd32(b, offs[i]), 0); /* the row width is not proven; the u32 at the offset is */
    agx_fwinit_free(&dev, &fw);
}

TEST(tabled_d6_zero_then_copy) {
    uint32_t src[32];
    struct agx_fwinit_tabled_in in = {0};

    for (unsigned i = 0; i < 32; i++)
        src[i] = 0x1000u + i * 7;
    in.src_1c870 = src;
    td_fill();
    CHECK_EQ(agx_fwinit_blk0_tabled(td_blk, &in), AGX_OK);
    for (unsigned k = 0; k < 32; k++)
        CHECK_EQ(rd32(td_blk, 0x1ae4 + 4 * k), src[k]);
    CHECK_EQ(td_blk[0x1ae3], 0xa5);
    CHECK_EQ(td_blk[0x1b64], 0xa5);
    CHECK_EQ(td_blk[0x1a24], 0xa5); /* n1 == 0: D4 not touched */
    CHECK_EQ(td_blk[0x1a64], 0xa5);
    CHECK_EQ(td_blk[0x1cac], 0xa5);
}

TEST(tabled_d4_fourth_percentages_and_last_100) {
    uint32_t src[32] = {0}, T[4] = {0, 10, 20, 40};
    struct agx_fwinit_tabled_in in = {0};

    in.n1 = 4; in.cur = 1; in.src_1c870 = src; in.t_1d140 = T;
    td_fill();
    CHECK_EQ(agx_fwinit_blk0_tabled(td_blk, &in), AGX_OK);
    CHECK_EQ(rd32(td_blk, 0x1a24), 0);
    CHECK_EQ(rd32(td_blk, 0x1a28), td_f32bits(0.0f));
    CHECK_EQ(rd32(td_blk, 0x1a2c), td_f32bits(100.0f * (float)(20u - 10u) / (float)(40u - 10u)));
    CHECK_EQ(rd32(td_blk, 0x1a30), 0x42c80000u);
    CHECK_EQ(td_blk[0x1a34], 0xa5);
}

TEST(tabled_d5_nan_fill_only_below_n2) {
    uint32_t src[32] = {0};
    struct agx_fwinit_tabled_in in = {0};

    in.n2 = 3; in.src_1c870 = src;
    td_fill();
    CHECK_EQ(agx_fwinit_blk0_tabled(td_blk, &in), AGX_OK);
    for (unsigned i = 0; i < 3; i++)
        CHECK_EQ(rd32(td_blk, 0x1a64 + 4 * i), 0x7fc00000u);
    CHECK_EQ(td_blk[0x1a70], 0xa5);
    CHECK_EQ(td_blk[0x1a63], 0xa5);
    CHECK_EQ(td_blk[0x1cac], 0xa5); /* g4fe clear: no D8 */
}

TEST(tabled_d8_block_and_rows_when_g4fe) {
    uint32_t src[32] = {0}, s18[2] = {5000000, 7500000}, s58[4] = {1, 2, 3, 4}, sd8[4] = {11, 12, 13, 14};
    struct agx_fwinit_tabled_in in = {0};

    in.n2 = 2; in.g4fe = 1; in.f1c = 0x77; in.n_1e314 = 2;
    in.src_1c870 = src; in.src_1e318 = s18; in.src_1e358 = s58; in.src_1e3d8 = sd8;
    td_fill();
    CHECK_EQ(agx_fwinit_blk0_tabled(td_blk, &in), AGX_OK);
    CHECK_EQ(rd32(td_blk, 0x1cac), 1);
    CHECK_EQ(rd32(td_blk, 0x1cb0), 0x77);
    CHECK_EQ(rd32(td_blk, 0x1cb4), 5);
    CHECK_EQ(rd32(td_blk, 0x1cb8), 7);
    CHECK_EQ(rd32(td_blk, 0x1cbc), 0); /* zeroed */
    CHECK_EQ(rd32(td_blk, 0x1cf4), 1);
    CHECK_EQ(rd32(td_blk, 0x1cf8), 2);
    CHECK_EQ(rd32(td_blk, 0x1cfc), 3);
    CHECK_EQ(rd32(td_blk, 0x1d00), 4);
    CHECK_EQ(rd32(td_blk, 0x1d74), 11);
    CHECK_EQ(rd32(td_blk, 0x1d78), 12);
    CHECK_EQ(rd32(td_blk, 0x1d7c), 13);
    CHECK_EQ(rd32(td_blk, 0x1d80), 14);
    CHECK_EQ(rd32(td_blk, 0x1df0), 0);   /* last zeroed word */
    CHECK_EQ(td_blk[0x1df4], 0xa5);
    CHECK_EQ(td_blk[0x1cab], 0xa5);
    /* the NaN fill of D5 also ran (g4e0 == 0) */
    CHECK_EQ(rd32(td_blk, 0x1a64), 0x7fc00000u);
}

TEST(tabled_d4_fourth_uses_64bit_subtraction) {
    uint32_t src[32] = {0}, T[4] = {0, 10, 5, 40};
    struct agx_fwinit_tabled_in in = {0};

    in.n1 = 4; in.cur = 1; in.src_1c870 = src; in.t_1d140 = T;
    td_fill();
    CHECK_EQ(agx_fwinit_blk0_tabled(td_blk, &in), AGX_OK);
    CHECK_EQ(rd32(td_blk, 0x1a2c),
             td_f32bits(100.0f * (float)((uint64_t)T[2] - T[1]) / (float)((uint64_t)T[3] - T[1])));
    CHECK_EQ(rd32(td_blk, 0x1a30), 0x42c80000u);
}

TEST(tabled_d8_n2_zero_writes_cac_minus_one) {
    uint32_t src[32] = {0};
    struct agx_fwinit_tabled_in in = {0};

    in.g4fe = 1; in.f1c = 0x55; in.src_1c870 = src;
    td_fill();
    CHECK_EQ(agx_fwinit_blk0_tabled(td_blk, &in), AGX_OK);
    CHECK_EQ(rd32(td_blk, 0x1cac), 0xffffffffu);
    CHECK_EQ(rd32(td_blk, 0x1cb0), 0x55);
}

TEST(tabled_d8_row_count_one_and_refusals) {
    uint32_t src[32] = {0}, s18[2] = {1000000, 2000000}, s58[4] = {1, 2, 3, 4}, sd8[4] = {11, 12, 13, 14};
    struct agx_fwinit_tabled_in in = {0};

    in.n2 = 2; in.g4fe = 1; in.n_1e314 = 1;
    in.src_1c870 = src; in.src_1e318 = s18; in.src_1e358 = s58; in.src_1e3d8 = sd8;
    td_fill();
    CHECK_EQ(agx_fwinit_blk0_tabled(td_blk, &in), AGX_OK);
    CHECK_EQ(rd32(td_blk, 0x1cf4), 1);
    CHECK_EQ(rd32(td_blk, 0x1cf8), 0);
    CHECK_EQ(rd32(td_blk, 0x1cfc), 3);
    CHECK_EQ(rd32(td_blk, 0x1d00), 0);
    CHECK_EQ(rd32(td_blk, 0x1d74), 11);
    CHECK_EQ(rd32(td_blk, 0x1d78), 0);
    CHECK_EQ(rd32(td_blk, 0x1d7c), 13);
    CHECK_EQ(rd32(td_blk, 0x1d80), 0);

    td_fill();
    in.n_1e314 = 3;
    CHECK_EQ(agx_fwinit_blk0_tabled(td_blk, &in), AGX_EINVAL);
    in.n_1e314 = 0; in.n2 = 1; in.src_1e318 = NULL;
    CHECK_EQ(agx_fwinit_blk0_tabled(td_blk, &in), AGX_EINVAL);
    in.src_1e318 = s18; in.n_1e314 = 1; in.src_1e358 = NULL;
    CHECK_EQ(agx_fwinit_blk0_tabled(td_blk, &in), AGX_EINVAL);
    in.src_1e358 = s58; in.src_1e3d8 = NULL; /* FR2-TEXT (AU3-6 L-a): the src_1e3d8 refusal */
    CHECK_EQ(agx_fwinit_blk0_tabled(td_blk, &in), AGX_EINVAL);
    for (unsigned i = 0; i < sizeof td_blk; i++)
        CHECK_EQ(td_blk[i], 0xa5);
}

TEST(tabled_unresolved_when_g4e0_nonzero_writes_nothing) {
    uint32_t src[32] = {0};
    struct agx_fwinit_tabled_in in = {0};

    in.n2 = 2; in.g4e0 = 1; in.src_1c870 = src;
    td_fill();
    CHECK_EQ(agx_fwinit_blk0_tabled(td_blk, &in), AGX_EUNRESOLVED);
    for (unsigned i = 0; i < sizeof td_blk; i++)
        CHECK_EQ(td_blk[i], 0xa5);
    in.n2 = 0; /* g4e0 matters only with n2 != 0 */
    CHECK_EQ(agx_fwinit_blk0_tabled(td_blk, &in), AGX_OK);
}

TEST(tabled_rejects_counts_above_16) {
    uint32_t src[32] = {0}, T[17] = {0};
    struct agx_fwinit_tabled_in in = {0};

    in.src_1c870 = src; in.t_1d140 = T;
    td_fill();
    in.n1 = 17;
    CHECK_EQ(agx_fwinit_blk0_tabled(td_blk, &in), AGX_EINVAL);
    in.n1 = 2; in.cur = 2;
    CHECK_EQ(agx_fwinit_blk0_tabled(td_blk, &in), AGX_EINVAL);
    in.n1 = 0; in.cur = 0; in.n2 = 17;
    CHECK_EQ(agx_fwinit_blk0_tabled(td_blk, &in), AGX_EINVAL);
    in.n2 = 0; in.src_1c870 = NULL;
    CHECK_EQ(agx_fwinit_blk0_tabled(td_blk, &in), AGX_EINVAL);
    CHECK_EQ(agx_fwinit_blk0_tabled(NULL, &in), AGX_EINVAL);
    CHECK_EQ(agx_fwinit_blk0_tabled(td_blk, NULL), AGX_EINVAL);
    for (unsigned i = 0; i < sizeof td_blk; i++)
        CHECK_EQ(td_blk[i], 0xa5); /* nothing written on any refusal */
}

/* ---- AU4-3: per-resource kext classes (U-15a, R-VR3-1) ---- */
TEST(res_kext_table_matches_kext) {
    static const struct { uint64_t options; uint32_t flags; uint8_t range; enum agx_uat_class cls; } want[AGX_FWRES_COUNT] = {
        [AGX_FWRES_T1] = {0x20900000084ULL, 0x3, 9, AGX_UAT_CLASS_SHARED_RW},
        [AGX_FWRES_T2] = {0x800000084ULL, 0xb, 8, AGX_UAT_CLASS_FWBUF_RW},
        [AGX_FWRES_CFG] = {0x10800000084ULL, 0x9, 8, AGX_UAT_CLASS_FWBUF_RO},
        [AGX_FWRES_E4] = {0x20900000084ULL, 0x3, 9, AGX_UAT_CLASS_SHARED_RW},
        [AGX_FWRES_RECORD] = {0x10800000005ULL, 0x9, 8, AGX_UAT_CLASS_FWBUF_RO},
        [AGX_FWRES_BLOCK] = {0x10800000005ULL, 0x9, 8, AGX_UAT_CLASS_FWBUF_RO},
    };
    for (int r = 0; r < AGX_FWRES_COUNT; r++) {
        struct agx_fwres_kext k;

        CHECK_EQ(agx_fwinit_res_kext((enum agx_fwinit_res)r, &k), AGX_OK);
        CHECK_EQ(k.options, want[r].options);
        CHECK_EQ(k.flags, want[r].flags);
        CHECK_EQ(k.gart_range, want[r].range);
        CHECK_EQ((int)k.cls, (int)want[r].cls);
    }
}

TEST(res_kext_flags_equal_kext_replay) {
    for (int r = 0; r < AGX_FWRES_COUNT; r++) {
        struct agx_fwres_kext k;
        uint64_t va;
        uint32_t fl;

        CHECK_EQ(agx_fwinit_res_kext((enum agx_fwinit_res)r, &k), AGX_OK);
        va = k.gart_range == 9 ? 0xfffffc20c0004000ULL : 0xfffffc2000004000ULL;
        fl = 0;
        CHECK_EQ(agx_uat_kext_flags(k.options, va, 0x14, 3, &fl), AGX_OK);
        CHECK_EQ(fl, k.flags);
        /* the replay only tests md direction == 2 (VR4 Q3); 1 and 3 give the same flags.  Direction 7 is outside agx_uat_kext_flags' 1..3 domain
         * (AGX_EINVAL): Ruling AU4-3, the function is not widened here. */
        for (unsigned dir = 1; dir <= 3; dir += 2) {
            fl = 0;
            CHECK_EQ(agx_uat_kext_flags(k.options, va, 0x14, dir, &fl), AGX_OK);
            CHECK_EQ(fl, k.flags);
        }
    }
    {
        uint32_t fl = 0;

        CHECK_EQ(agx_uat_kext_flags(0x0000000a00000007ULL, 0xfffffc2180000000ULL, 0x14, 3, &fl), AGX_OK);
        CHECK_EQ(fl, 0x7); /* region 17 -> AGX_UAT_CLASS_FW_MMIO */
    }
}

TEST(res_kext_class_leaf_equals_pte_live) {
    for (int r = 0; r < AGX_FWRES_COUNT; r++) {
        struct agx_fwres_kext k;

        CHECK_EQ(agx_fwinit_res_kext((enum agx_fwinit_res)r, &k), AGX_OK);
        for (int bank = 0; bank < 2; bank++) {
            uint64_t live = 0;

            CHECK_EQ(agx_uat_pte_live(0x812344000ULL, k.flags, bank, &live), AGX_OK);
            CHECK_EQ(agx_uat_pte_encode(0x812344000ULL, k.cls, bank), live);
        }
    }
}

TEST(res_kext_rejects_bad_index) {
    struct agx_fwres_kext k;

    memset(&k, 0x5a, sizeof k);
    CHECK_EQ(agx_fwinit_res_kext(AGX_FWRES_COUNT, &k), AGX_EINVAL);
    CHECK_EQ(k.flags, 0x5a5a5a5au); /* untouched */
    CHECK_EQ(agx_fwinit_res_kext((enum agx_fwinit_res)99, &k), AGX_EINVAL);
    CHECK_EQ(agx_fwinit_res_kext(AGX_FWRES_T1, NULL), AGX_EINVAL);
}

/* ---- Plan AU4-4 (U-13b): the firmware-visible buffers get VAs in the kext gart ranges 8 and 9 of the firmware CPU's slot 2 ---- */

TEST(alloc_assigns_range8_and_range9_vas) {
    agx_dev dev = {.os = &f.os};
    struct agx_fwinit fw = make_fw();
    static const enum agx_fwinit_res r8[] = {AGX_FWRES_T2, AGX_FWRES_CFG, AGX_FWRES_RECORD, AGX_FWRES_BLOCK}, r9[] = {AGX_FWRES_T1, AGX_FWRES_E4};
    uint64_t at;

    fake_os_init(&f);
    CHECK_EQ(agx_fwinit_alloc(&dev, &fw), AGX_OK); /* both bases 0: the band bases */
    /* range 9 (T1, E4) from the FW9 band base, range 8 (T2, CFG, RECORD, BLOCK in enum order) from the FW8 band base, back to back */
    at = AGX_MM_FW9_BASE;
    for (unsigned i = 0; i < 2; i++) {
        CHECK_EQ(fw.res[r9[i]].fwva, at);
        at += fw.res[r9[i]].bytes;
    }
    CHECK(at <= AGX_MM_FW9_RTKIT_BASE); /* below the RTKit part of range 9 */
    at = AGX_MM_FW8_BASE;
    for (unsigned i = 0; i < 4; i++) {
        CHECK_EQ(fw.res[r8[i]].fwva, at);
        at += fw.res[r8[i]].bytes;
    }
    CHECK(at <= agx_mm_band_end(AGX_MM_BAND_FW8));
    for (int i = 0; i < AGX_FWRES_COUNT; i++) {
        struct agx_fwres_kext k;

        CHECK_EQ(fw.res[i].fwva & 0x3fff, 0);
        CHECK(agx_fwcpu_va_ok(fw.res[i].fwva, fw.res[i].bytes)); /* every one is reachable by the firmware CPU */
        CHECK_EQ(agx_fwinit_res_kext((enum agx_fwinit_res)i, &k), AGX_OK);
        CHECK(fw.res[i].fwva >= agx_mm_band_base(k.gart_range == 8 ? AGX_MM_BAND_FW8 : AGX_MM_BAND_FW9));
        CHECK(fw.res[i].fwva + fw.res[i].bytes <= agx_mm_band_end(k.gart_range == 8 ? AGX_MM_BAND_FW8 : AGX_MM_BAND_FW9));
    }
    CHECK_EQ(fw.res[AGX_FWRES_T1].fwva, 0xfffffc20c0000000ULL);
    CHECK_EQ(fw.res[AGX_FWRES_E4].fwva, 0xfffffc20c0000000ULL + 0x34000);
    CHECK_EQ(fw.res[AGX_FWRES_T2].fwva, 0xfffffc2000000000ULL);
    CHECK_EQ(fw.res[AGX_FWRES_BLOCK].fwva, 0xfffffc2000000000ULL + 0x178000 + 0x4000 + 0x4000);
    /* every VA written into the blocks follows */
    CHECK_EQ(fw.params.shared_state_fwva, 0xfffffc20c0000000ULL + 0x2a380);
    CHECK_EQ(fw.params.flags_fwva, 0xfffffc2000000000ULL + 0xf200);
    agx_fwinit_free(&dev, &fw);
    /* explicit bases inside the bands */
    fw = make_fw();
    fw.params.va8_base = AGX_MM_FW8_BASE + 0x100000;
    fw.params.va9_base = AGX_MM_FW9_BASE + 0x200000;
    CHECK_EQ(agx_fwinit_alloc(&dev, &fw), AGX_OK);
    CHECK_EQ(fw.res[AGX_FWRES_T2].fwva, AGX_MM_FW8_BASE + 0x100000);
    CHECK_EQ(fw.res[AGX_FWRES_T1].fwva, AGX_MM_FW9_BASE + 0x200000);
    agx_fwinit_free(&dev, &fw);
    CHECK_EQ(f.live_allocs, 0);
}

TEST(alloc_refuses_unaligned_or_overflowing_band) {
    agx_dev dev = {.os = &f.os};
    static const struct { uint64_t va8, va9; const char *why; } bad[] = {
        {AGX_MM_FW8_BASE + 0x1000, 0, "va8 not 16 KiB aligned"},
        {0, AGX_MM_FW9_BASE + 0x2000, "va9 not 16 KiB aligned"},
        {0xfffffc20c0000000ULL - 0x4000, 0, "range 8 runs past its band"},
        {0, AGX_MM_FW9_RTKIT_BASE - 0x4000, "range 9 runs into the RTKit part"},
        {0xf00000000ULL, 0, "a bank-0 va8"},
        {0, 0xf00000000ULL, "a bank-0 va9"},
        {AGX_MM_FW9_BASE, 0, "va8 in range 9"},
        {0, AGX_MM_FW8_BASE, "va9 in range 8"},
        {0, AGX_MM_REGWIN_BASE, "va9 in range 10"},
        {AGX_MM_FW8_MAP_BASE, 0, "A8-MM: va8 inside agx_mm_map's window of range 8"},
        {0, AGX_MM_FW9_MAP_BASE, "A8-MM: va9 inside agx_mm_map's window of range 9"},
        {AGX_MM_FW8_MAP_BASE - 0x4000, 0, "A8-MM: range 8 runs into agx_mm_map's window"},
        {0, AGX_MM_FW9_MAP_BASE - 0x4000, "A8-MM: range 9 runs into agx_mm_map's window"},
    };

    fake_os_init(&f);
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        struct agx_fwinit fw = make_fw();

        fw.params.va8_base = bad[i].va8;
        fw.params.va9_base = bad[i].va9;
        if (agx_fwinit_alloc(&dev, &fw) != AGX_EINVAL)
            fprintf(stderr, "  not refused: %s\n", bad[i].why);
        CHECK_EQ(agx_fwinit_alloc(&dev, &fw), AGX_EINVAL);
        CHECK(fw.res[AGX_FWRES_T1].va == NULL);
    }
    CHECK_EQ(f.live_allocs, 0);
}

TEST(block_va_feeds_checked_init_word) {
    agx_dev dev = {.os = &f.os};
    struct agx_fwinit fw = make_fw();
    uint64_t word = 0;

    fake_os_init(&f);
    CHECK_EQ(agx_fwinit_alloc(&dev, &fw), AGX_OK);
    CHECK_EQ(agx_rtkit_gfx_init_word_checked(agx_fwinit_block_gpu_va(&fw), &word), AGX_OK);
    CHECK_EQ(word, AGX_RTKIT_GFX_INIT_WORD | (agx_fwinit_block_gpu_va(&fw) & AGX_RTKIT_GFX_INIT_ADDR_MASK));
    CHECK_EQ(agx_fwcpu_init_va(word), agx_fwinit_block_gpu_va(&fw)); /* the firmware reads the block where the host mapped it */
    agx_fwinit_free(&dev, &fw);
}

/* ---- S1-B: the Windows-owned-RAM bound (core/agx_winram.h) ---------------------------------------------------------- */

/* the pure bound check: [pa, pa+bytes) must lie below the exclusive top; no wrap; a bound must be supplied */
TEST(winram_check_bounds) {
    CHECK_EQ(agx_winram_check(0x1000, 0x4000, 0x10000000000ULL), AGX_OK);
    CHECK_EQ(agx_winram_check(0xffc0000000ULL, 0x4000000, 0x10000000000ULL), AGX_OK); /* ends exactly at the top */
    CHECK_EQ(agx_winram_check(0x10000000000ULL, 0x4000, 0x10000000000ULL), AGX_EPOLICY); /* at the top: outside */
    CHECK_EQ(agx_winram_check(0x1000, 0x4000, 0x4000), AGX_EPOLICY); /* ends above the top */
    CHECK_EQ(agx_winram_check(0x10bfff24000ULL, 0x4000, 0x10bc89f8000ULL), AGX_EPOLICY); /* a carve-out page above the top */
    CHECK_EQ(agx_winram_check(0x1000, 0x4000, 0), AGX_EINVAL); /* no bound supplied: the glue must refuse, not the check allow */
    CHECK_EQ(agx_winram_check(0xfffffffffffff000ULL, 0x4000, 0x10000000000ULL), AGX_EINVAL); /* the range wraps */
    CHECK_EQ(agx_winram_check(0x1000, 0, 0x2000), AGX_OK); /* an empty range fits anywhere below the top */
    CHECK_EQ(agx_winram_check(0x3000, 0, 0x2000), AGX_EPOLICY); /* but not past it */
}

/* the dev-bound form: 0 (the default) means "not supplied" and stays unchecked; a bound checks every range */
TEST(winram_dev_check_uses_the_dev_bound) {
    agx_dev dev = {.winram_top = 0x10bc89f8000ULL};

    CHECK_EQ(agx_winram_dev_check(NULL, 0x10bfff24000ULL, 0x4000), AGX_OK); /* no dev: unchecked (host fixtures) */
    CHECK_EQ(agx_winram_dev_check(&dev, 0x10bc0000000ULL, 0x8000000), AGX_OK);
    CHECK_EQ(agx_winram_dev_check(&dev, 0x10bc89f8000ULL, 0x4000), AGX_EPOLICY); /* at the top: outside */
    dev.winram_top = 0;
    CHECK_EQ(agx_winram_dev_check(&dev, 0x10bfff24000ULL, 0x4000), AGX_OK); /* not supplied: unchecked */
}

/* a firmware buffer at or above the top (a carve-out the invariant forbids) is refused before any map:
 * the whole allocation is undone, nothing is left */
TEST(alloc_refuses_buffers_above_the_winram_top_and_undoes_everything) {
    agx_dev dev = {.os = &f.os, .winram_top = 0x1000}; /* every coherent PA is above this */
    struct agx_fwinit fw = make_fw();

    fake_os_init(&f);
    CHECK_EQ(agx_fwinit_alloc(&dev, &fw), AGX_EPOLICY);
    CHECK_EQ(f.live_allocs, 0);
    for (int i = 0; i < AGX_FWRES_COUNT; i++)
        CHECK(fw.res[i].va == NULL);
}

/* a bound above every buffer changes nothing */
TEST(alloc_passes_with_the_winram_bound_above_every_buffer) {
    agx_dev dev = {.os = &f.os, .winram_top = UINT64_MAX};
    struct agx_fwinit fw = make_fw();

    fake_os_init(&f);
    CHECK_EQ(agx_fwinit_alloc(&dev, &fw), AGX_OK);
    agx_fwinit_free(&dev, &fw);
}

/* ---- interface magic scan ---- */

static uint32_t movz(unsigned rd, unsigned hw, uint32_t imm) { return 0xd2800000u | hw << 21 | imm << 5 | rd; }
static uint32_t movk(unsigned rd, unsigned hw, uint32_t imm) { return 0xf2800000u | hw << 21 | imm << 5 | rd; }

TEST(magic_scan_finds_one_run_in_any_movk_order) {
    uint32_t t[] = {0xd503201f, movz(8, 0, 0x04c0), movk(8, 2, 0x4339), movk(8, 1, 0x8728), movk(8, 3, 0x0c8e), 0xd65f03c0};
    uint64_t m = 0;

    CHECK_EQ(agx_fwinit_magic_scan(t, sizeof t / 4, &m), AGX_OK);
    CHECK_EQ(m, AGX_INIT_MAGIC_3514_60);
    CHECK_EQ(agx_fwinit_magic_known(m), AGX_OK);
    /* the same run twice is still one value */
    uint32_t u[8];
    memcpy(u, t + 1, 16);
    memcpy(u + 4, t + 1, 16);
    m = 0;
    CHECK_EQ(agx_fwinit_magic_scan(u, 8, &m), AGX_OK);
    CHECK_EQ(m, AGX_INIT_MAGIC_3514_60);
}

TEST(magic_scan_refusals) {
    uint64_t m = 7;
    uint32_t good[] = {movz(1, 0, 0x04c0), movk(1, 1, 0x8728), movk(1, 2, 0x0339), movk(1, 3, 0x0c8e)};
    uint32_t other_reg[] = {movz(1, 0, 0x04c0), movk(2, 1, 0x8728), movk(1, 2, 0x0339), movk(1, 3, 0x0c8e)};
    uint32_t dup_hw[] = {movz(1, 0, 0x04c0), movk(1, 1, 0x8728), movk(1, 1, 0x0339), movk(1, 3, 0x0c8e)};
    uint32_t w32[] = {movz(1, 0, 0x04c0) & 0x7fffffffu, movk(1, 1, 0x8728), movk(1, 2, 0x0339), movk(1, 3, 0x0c8e)};
    uint32_t wrong[] = {movz(1, 0, 0x04c1), movk(1, 1, 0x8728), movk(1, 2, 0x0339), movk(1, 3, 0x0c8e)};
    uint32_t movk_first[] = {movk(1, 0, 0x04c0), movk(1, 1, 0x8728), movk(1, 2, 0x0339), movk(1, 3, 0x0c8e)};
    uint32_t two[8];

    CHECK_EQ(agx_fwinit_magic_scan(good, 4, &m), AGX_OK);
    CHECK_EQ(agx_fwinit_magic_scan(good, 3, &m), AGX_EUNRESOLVED); /* truncated run */
    CHECK_EQ(agx_fwinit_magic_scan(other_reg, 4, &m), AGX_EUNRESOLVED);
    CHECK_EQ(agx_fwinit_magic_scan(dup_hw, 4, &m), AGX_EUNRESOLVED);
    CHECK_EQ(agx_fwinit_magic_scan(w32, 4, &m), AGX_EUNRESOLVED);
    CHECK_EQ(agx_fwinit_magic_scan(wrong, 4, &m), AGX_EUNRESOLVED);
    CHECK_EQ(agx_fwinit_magic_scan(movk_first, 4, &m), AGX_EUNRESOLVED);
    memcpy(two, good, 16);
    memcpy(two + 4, good, 16);
    two[6] = movk(1, 2, 0x4339); /* second run: a different V */
    CHECK_EQ(agx_fwinit_magic_scan(two, 8, &m), AGX_EINVAL);
    m = 7;
    CHECK_EQ(agx_fwinit_magic_scan(NULL, 4, &m), AGX_EINVAL);
    CHECK_EQ(agx_fwinit_magic_scan(good, 0, &m), AGX_EINVAL);
    CHECK_EQ(agx_fwinit_magic_scan(good, 4, NULL), AGX_EINVAL);
    CHECK_EQ(m, 7);
    CHECK_EQ(agx_fwinit_magic_known(0x0c8e0339872804c1ULL), AGX_EUNRESOLVED);
    CHECK_EQ(agx_fwinit_magic_known(AGX_INIT_MAGIC), AGX_OK);
}

static void scan_image(const char *path, uint64_t want) {
    FILE *fp = fopen(path, "rb");
    static uint32_t buf[0x50000 / 4];
    uint64_t m = 0;

    if (!fp) {
        printf("SKIP magic_scan %s (absent)\n", path);
        return;
    }
    CHECK_EQ(fseek(fp, 0x4000, SEEK_SET), 0);
    CHECK_EQ(fread(buf, 1, sizeof buf, fp), sizeof buf);
    fclose(fp);
    CHECK_EQ(agx_fwinit_magic_scan(buf, sizeof buf / 4, &m), AGX_OK);
    CHECK_EQ(m, want);
}

TEST(magic_scan_real_image_3514_0_15) {
    scan_image("./scratch/macos-m5-dump/analysis/fw-payloads/armfw_g17x.0.macho", 0x0c8e0339872804c0ULL);
}

TEST(magic_scan_real_image_3514_60_8) {
    scan_image("./scratch/macos-m5-dump-27.3/analysis/fw/armfw_g17x.0.macho", 0x0c8e4339872804c0ULL);
}

/* ---- KSM one-time setup, WORK-SUBMISSION-RE.md section 3 (3514.60.8 offsets, written as they are: no agx_fwinit_blk0_off shift) ---- */
static const agx_fwinit_ksm_in test_ksm = {
    .present = 1,
    .cq_gpu = {0x1000000000ULL, 0x1000020000ULL, 0x1000040000ULL, 0x1000060000ULL},
    .cq_fwva = {0xfffffc2100000000ULL, 0xfffffc2100020000ULL, 0xfffffc2100040000ULL, 0xfffffc2100060000ULL},
    .shared_fwva = 0xfffffc21000a0000ULL,
};

TEST(init_data_writes_the_ksm_fields_for_the_3514_60_image_only_and_nothing_else) {
    agx_dev dev = {.os = &f.os};
    struct agx_fwinit fw = make_fw();
    static uint8_t plain[0x2850];
    uint8_t *b;

    fake_os_init(&f);
    fw.params.init_magic = AGX_INIT_MAGIC_3514_60;
    CHECK_EQ(agx_fwinit_alloc(&dev, &fw), AGX_OK);
    b = blk0(&fw);
    CHECK_EQ(agx_fwinit_init_data(&dev, &fw), AGX_OK);
    memcpy(plain, b, sizeof plain);
    /* absent: nothing in +0x2730..+0x27e7 (the gate at +0x272c and the shifted +0x27ec row are the old constants) */
    for (unsigned o = 0x2730; o < 0x27e8; o++)
        CHECK_EQ(plain[o], 0);
    fw.params.ksm = test_ksm;
    memset(b, 0xa5, 0x2850);
    CHECK_EQ(agx_fwinit_init_data(&dev, &fw), AGX_OK);
    CHECK_EQ(rd32(b, 0x2730), 1u);
    CHECK_EQ(rd64(b, 0x2734), 1u);
    CHECK_EQ(rd32(b, 0x273c), 0x100u);
    for (unsigned i = 0; i < 4; i++) {
        CHECK_EQ(rd64(b, 0x2740 + 0x20 * i), test_ksm.cq_gpu[i]);
        CHECK_EQ(rd64(b, 0x2748 + 0x20 * i), test_ksm.cq_fwva[i]);
        CHECK_EQ(rd32(b, 0x2750 + 0x20 * i), 0x800u);
        CHECK_EQ(rd32(b, 0x2754 + 0x20 * i), 0x40u);
        CHECK_EQ(rd32(b, 0x2758 + 0x20 * i), i);
        CHECK_EQ(rd32(b, 0x275c + 0x20 * i), 0u);
    }
    CHECK_EQ(rd64(b, 0x27e0), test_ksm.shared_fwva);
    CHECK_EQ(rd32(b, 0x272c), 0u);  /* the gate */
    CHECK_EQ(rd32(b, 0x27ec), 1u);  /* old +0x27e8, shifted: not overwritten */
    /* every other byte equals the block without KSM */
    for (unsigned o = 0; o < sizeof plain; o++) {
        if ((o >= 0x2730 && o < 0x2740) || (o >= 0x2740 && o < 0x27c0) || (o >= 0x27e0 && o < 0x27e8))
            continue;
        if (b[o] != plain[o]) {
            CHECK_EQ(o, 0xffffffffu);
            break;
        }
    }
    /* another magic with KSM supplied: AGX_EUNRESOLVED and nothing written */
    fw.params.init_magic = 0;
    memset(b, 0xa5, 0x2850);
    CHECK_EQ(agx_fwinit_init_data(&dev, &fw), AGX_EUNRESOLVED);
    CHECK_EQ(b[0x2730], 0xa5);
    CHECK_EQ(b[0], 0xa5);
    /* a zero VA is refused */
    fw.params.init_magic = AGX_INIT_MAGIC_3514_60;
    fw.params.ksm.cq_gpu[2] = 0;
    CHECK_EQ(agx_fwinit_init_data(&dev, &fw), AGX_EINVAL);
    CHECK_EQ(b[0], 0xa5);
    agx_fwinit_free(&dev, &fw);
}

/* ---- G1 (GFX1 bring-up): without the role-1 input every block is byte-identical to the one-firmware build ----
 * FNV-1a over every firmware buffer and both offset tables after agx_fwinit_init_data, for the two role-0 init-word variants. The
 * constants were taken from the core before the role-1 input existed (commit 144ed07b); a change of any byte without fw1_present
 * turns this red. */
static uint64_t fnv(uint64_t h, const void *p, size_t n)
{
    const uint8_t *b = p;

    for (size_t i = 0; i < n; i++)
        h = (h ^ b[i]) * 0x100000001b3ULL;
    return h;
}

static uint64_t fw_digest(_Bool fw1_absent)
{
    agx_dev dev = {.os = &f.os};
    struct agx_fwinit fw = make_fw();
    uint64_t h = 0xcbf29ce484222325ULL;

    fake_os_init(&f);
    fw.params.init_magic = AGX_INIT_MAGIC_3514_60;
    fw.params.fw1_absent = fw1_absent;
    fw.params.regions[AGX_FWINIT_BLK0_REGWIN] = (agx_fwinit_region){.present = 1, .flags = 2, .count = 1, .length = 0x21500,
                                                                     .base = 0x2300000000ULL, .fwva = AGX_MM_REGWIN_BASE};
    if (agx_fwinit_alloc(&dev, &fw) != AGX_OK || agx_fwinit_init_data(&dev, &fw) != AGX_OK)
        return 0;
    for (unsigned i = 0; i < AGX_FWRES_COUNT; i++) {
        h = fnv(h, &fw.res[i].fwva, 8);
        h = fnv(h, &fw.res[i].bytes, sizeof fw.res[i].bytes);
        h = fnv(h, fw.res[i].va, fw.res[i].bytes);
    }
    h = fnv(h, fw.t1_off, sizeof fw.t1_off);
    h = fnv(h, fw.t2_off, sizeof fw.t2_off);
    agx_fwinit_free(&dev, &fw);
    return h;
}

TEST(without_the_role1_input_every_block_is_byte_identical_to_the_one_firmware_build) {
    CHECK_EQ(fw_digest(0), 0x11ad17f354f27b99ULL);
    CHECK_EQ(fw_digest(1), 0x8416f3c51b2c73adULL);
}

/* ---- G1: the role-1 objects with params.fw1_present (kext 363.3.1, agx_fwinit.h "the role-1 firmware") ---- */

static struct agx_fwinit make_fw1(void)
{
    struct agx_fwinit fw = make_fw();

    fw.params.fw1_present = 1;
    fw.params.init_magic = AGX_INIT_MAGIC_3514_60;
    return fw;
}

TEST(fw1_packs_the_363_sizes_of_the_power_block_and_the_role1_region) {
    agx_dev dev = {.os = &f.os};
    struct agx_fwinit a = make_fw(), b = make_fw1();

    CHECK_EQ(agx_fwinit_t1_bytes(AGX_FWINIT_T1_HW, 0), 0x126b0);
    CHECK_EQ(agx_fwinit_t1_bytes(AGX_FWINIT_T1_HW, 1), 0x12728);
    CHECK_EQ(agx_fwinit_t2_bytes(AGX_FWINIT_T2_780, 0), 0x780);
    CHECK_EQ(agx_fwinit_t2_bytes(AGX_FWINIT_T2_780, 1), 0x790);
    CHECK_EQ(agx_fwinit_t1_bytes(0, 1), 0x2850);
    CHECK_EQ(agx_fwinit_t2_bytes(AGX_FWINIT_T2_E730, 1), 0xe730);
    CHECK_EQ(agx_fwinit_t1_bytes(AGX_FWINIT_T1_ENTRIES, 1), 0);
    fake_os_init(&f);
    CHECK_EQ(agx_fwinit_alloc(&dev, &a), AGX_OK);
    CHECK_EQ(agx_fwinit_alloc(&dev, &b), AGX_OK);
    CHECK_EQ(a.t1_off[AGX_FWINIT_T1_HW], 0x5380);
    for (unsigned i = 0; i <= AGX_FWINIT_T1_HW; i++)
        CHECK_EQ(b.t1_off[i], a.t1_off[i]);
    for (unsigned i = AGX_FWINIT_T1_HW + 1; i < AGX_FWINIT_T1_ENTRIES; i++)
        CHECK_EQ(b.t1_off[i], a.t1_off[i] + 0x80); /* entry 4 at 0x5380: +0x126b0 ends at 0x17a30 (-> 0x17a40), +0x12728 at 0x17aa8 (-> 0x17ac0) */
    for (unsigned i = 0; i <= AGX_FWINIT_T2_780; i++)
        CHECK_EQ(b.t2_off[i], a.t2_off[i]);
    for (unsigned i = AGX_FWINIT_T2_780 + 1; i < AGX_FWINIT_T2_ENTRIES; i++)
        CHECK_EQ(b.t2_off[i], a.t2_off[i] + 0x40); /* 0x790 rounds to 0x7c0 */
    CHECK(a.block1.va == NULL);
    CHECK_EQ(agx_fwinit_block1_gpu_va(&a), 0);
    CHECK(b.block1.va != NULL);
    CHECK_EQ(b.block1.bytes, AGX_FWINIT_BLOCK_BYTES);
    CHECK_EQ(b.block1.fwva, b.res[AGX_FWRES_BLOCK].fwva + AGX_FWINIT_BLOCK_BYTES); /* range 8, after the role-0 block */
    CHECK_EQ(agx_fwinit_block1_gpu_va(&b), b.block1.fwva);
    agx_fwinit_free(&dev, &b);
    agx_fwinit_free(&dev, &a);
    CHECK_EQ(f.live_allocs, 0);
}

static uint64_t t1va(const struct agx_fwinit *fw, unsigned e) { return fw->res[AGX_FWRES_T1].fwva + fw->t1_off[e]; }
static uint64_t t2va(const struct agx_fwinit *fw, unsigned e) { return fw->res[AGX_FWRES_T2].fwva + fw->t2_off[e]; }

TEST(fw1_role1_init_block_has_the_kext_qwords) {
    agx_dev dev = {.os = &f.os};
    struct agx_fwinit fw = make_fw1();
    const uint64_t *q, *q0;
    const uint8_t *raw;
    size_t nz = 0;

    fake_os_init(&f);
    f.dirty_allocs = 1;
    CHECK_EQ(agx_fwinit_alloc(&dev, &fw), AGX_OK);
    CHECK_EQ(agx_fwinit_init_data(&dev, &fw), AGX_OK);
    q = fw.block1.va;
    q0 = fw.res[AGX_FWRES_BLOCK].va;
    CHECK_EQ(q[AGX_INIT_Q_MAGIC], AGX_INIT_MAGIC_3514_60);
    CHECK_EQ(q[AGX_INIT_Q_RECORD_AREA], fw.res[AGX_FWRES_RECORD].fwva);
    CHECK_EQ(q[2], 0);
    CHECK_EQ(q[AGX_INIT_Q_SHARED_STATE], t1va(&fw, AGX_FWINIT_T1_STATE_ROLE1)); /* fw+0xbd0 */
    CHECK_EQ(q[AGX_INIT_Q_TUNING], fw.res[AGX_FWRES_CFG].fwva);               /* fw+0x388, shared */
    CHECK_EQ(q[AGX_INIT_Q_HOSTMAP_ROLE], 0x0000000100000001ULL);
    for (unsigned i = 0; i < AGX_INIT_GART_QWORDS; i++)
        CHECK_EQ(q[AGX_INIT_Q_GART_FIRST + i], q0[AGX_INIT_Q_GART_FIRST + i]);
    CHECK_EQ(q[19], 0);
    CHECK_EQ(q[20], 0);
    CHECK_EQ(q[AGX_INIT_Q_FLAGS], t2va(&fw, AGX_FWINIT_T2_FLAGS_ROLE1));    /* fw+0xbe8 */
    CHECK_EQ(q[AGX_INIT_Q_REGION_E730], 0);
    CHECK_EQ(q[AGX_INIT_Q_REGION_780], t2va(&fw, AGX_FWINIT_T2_780));      /* fw+0xcd0 */
    CHECK_EQ(q[AGX_INIT_Q_REGION_A8], t2va(&fw, AGX_FWINIT_T2_A8));        /* fw+0x398 */
    raw = fw.block1.va;
    for (size_t k = AGX_INIT_QWORDS * 8; k < fw.block1.bytes; k++)
        nz += raw[k] != 0;
    CHECK_EQ(nz, 0);
    /* role 0's block keeps its own slots */
    CHECK_EQ(q0[AGX_INIT_Q_SHARED_STATE], t1va(&fw, AGX_FWINIT_T1_STATE_ROLE0));
    CHECK_EQ(q0[AGX_INIT_Q_REGION_E730], t2va(&fw, AGX_FWINIT_T2_E730));
    CHECK_EQ(q0[AGX_INIT_Q_REGION_780], 0);
    agx_fwinit_free(&dev, &fw);
}

TEST(fw1_role1_state_block_gets_the_kext_fields_and_nothing_where_the_kext_writes_nothing) {
    agx_dev dev = {.os = &f.os};
    struct agx_fwinit fw = make_fw1();
    const uint8_t *b1;

    fake_os_init(&f);
    fw.params.state.obj_fwva[0] = 0x1111000;
    fw.params.state.obj_fwva[1] = 0x2222000;
    fw.params.state.obj_fwva[2] = 0x3333000;
    fw.params.state.obj_fwva[3] = 0x4444000;
    CHECK_EQ(agx_fwinit_alloc(&dev, &fw), AGX_OK);
    CHECK_EQ(agx_fwinit_init_data(&dev, &fw), AGX_OK);
    b1 = (const uint8_t *)fw.res[AGX_FWRES_T1].va + fw.t1_off[AGX_FWINIT_T1_STATE_ROLE1];
    CHECK_EQ(rd64(b1, 0x000), t1va(&fw, 0)); /* the one 0x2850 block both roles read */
    CHECK_EQ(rd64(b1, 0x008), t1va(&fw, AGX_FWINIT_T1_FWBRN));
    CHECK_EQ(rd64(b1, 0x010), t1va(&fw, 8));
    CHECK_EQ(rd64(b1, 0x200), t2va(&fw, AGX_FWINIT_T2_STATE200_ROLE1));
    CHECK_EQ(rd32(b1, 0x250), 0);
    CHECK_EQ(rd64(b1, AGX_FWINIT_BLK1_HW), t1va(&fw, AGX_FWINIT_T1_HW));
    CHECK_EQ(rd64(b1, 0x2d8), 0x1111000);
    CHECK_EQ(rd64(b1, 0x2e8), 0x3333000);
    CHECK_EQ(rd64(b1, 0x26c), 0); /* GFX1 reads these three; the kext writes them for role 0 only */
    CHECK_EQ(rd64(b1, 0x2e0), 0);
    CHECK_EQ(rd64(b1, 0x2f0), 0);
    CHECK_EQ(rd64(b1, 0x3e0), 0); /* no histogram mask for role 1 */
    for (unsigned o = 0; o < AGX_FWINIT_T1_HW_BYTES_FW1; o++) /* the power block is the firmware's: zero */
        if (((const uint8_t *)fw.res[AGX_FWRES_T1].va)[fw.t1_off[AGX_FWINIT_T1_HW] + o] != 0) {
            CHECK_EQ(o, 0xffffffffu);
            break;
        }
    agx_fwinit_free(&dev, &fw);
}

TEST(ksm_uma_table_goes_into_the_gpu_va_slot_of_both_state_blocks_and_the_fw_va_slot_of_role_0) {
    agx_dev dev = {.os = &f.os};
    struct agx_fwinit fw = make_fw1();
    const uint8_t *b1;

    fake_os_init(&f);
    fw.params.init_magic = AGX_INIT_MAGIC_3514_60;
    fw.params.ksm = test_ksm;
    fw.params.ksm.uma_gpu = 0x7200abc000ULL;
    fw.params.ksm.uma_fwva = 0x900def4000ULL;
    fw.params.state.obj_fwva[2] = 0x3333000; /* overridden by the table */
    CHECK_EQ(agx_fwinit_alloc(&dev, &fw), AGX_OK);
    CHECK_EQ(agx_fwinit_init_data(&dev, &fw), AGX_OK);
    b1 = (const uint8_t *)fw.res[AGX_FWRES_T1].va + fw.t1_off[AGX_FWINIT_T1_STATE_ROLE1];
    CHECK_EQ(rd64(state_block(&fw), 0x2e8), 0x7200abc000ULL);
    CHECK_EQ(rd64(state_block(&fw), 0x2f0), 0x900def4000ULL);
    CHECK_EQ(rd64(b1, 0x2e8), 0x7200abc000ULL); /* GFX1 programs register 0x14000 from it */
    CHECK_EQ(rd64(b1, 0x2f0), 0);
    agx_fwinit_free(&dev, &fw);
}

TEST(ksm_pbd_table_goes_into_state_block_2d8_of_both_roles_and_its_fw_va_into_role_0_2e0) {
    agx_dev dev = {.os = &f.os};
    struct agx_fwinit fw = make_fw1();
    const uint8_t *b1;

    fake_os_init(&f);
    fw.params.init_magic = AGX_INIT_MAGIC_3514_60;
    fw.params.ksm = test_ksm;
    fw.params.ksm.pbd_gpu = 0x7200bcd000ULL;
    fw.params.ksm.pbd_fwva = 0x900fed4000ULL;
    fw.params.state.obj_fwva[0] = 0x1111000; /* overridden by the table */
    fw.params.state.obj_fwva[1] = 0x2222000;
    CHECK_EQ(agx_fwinit_alloc(&dev, &fw), AGX_OK);
    CHECK_EQ(agx_fwinit_init_data(&dev, &fw), AGX_OK);
    b1 = (const uint8_t *)fw.res[AGX_FWRES_T1].va + fw.t1_off[AGX_FWINIT_T1_STATE_ROLE1];
    CHECK_EQ(rd64(state_block(&fw), 0x2d8), 0x7200bcd000ULL);
    CHECK_EQ(rd64(state_block(&fw), 0x2e0), 0x900fed4000ULL); /* role 0's a vendor constant */
    CHECK_EQ(rd64(b1, 0x2d8), 0x7200bcd000ULL); /* GFX1 programs register 0x10218 from it */
    CHECK_EQ(rd64(b1, 0x2e0), 0);
    agx_fwinit_free(&dev, &fw);
}

TEST(fw1_cross_links_take_the_363_offsets_and_the_macos_values) {
    agx_dev dev = {.os = &f.os};
    struct agx_fwinit fw = make_fw1();
    uint8_t *e730, *r1;

    fake_os_init(&f);
    fw.params.fw1_absent = 1; /* ignored with fw1_present */
    CHECK_EQ(agx_fwinit_alloc(&dev, &fw), AGX_OK);
    CHECK_EQ(agx_fwinit_init_data(&dev, &fw), AGX_OK);
    e730 = t2_entry(&fw, AGX_FWINIT_T2_E730);
    r1 = t2_entry(&fw, AGX_FWINIT_T2_780);
    CHECK_EQ(rd64(e730, 0xe720), t2va(&fw, AGX_FWINIT_T2_780) + 0x784);
    CHECK_EQ(rd32(r1, 0x784), 1);
    CHECK_EQ(rd64(r1, 0x788), t2va(&fw, AGX_FWINIT_T2_E730) + 0xe71c);
    CHECK_EQ(rd32(r1, 0x774), 0);
    CHECK_EQ(rd64(r1, 0x778), 0);
    CHECK_EQ(rd32(e730, 0xe71c), 0);
    CHECK_EQ(rd32(e730, 0xe714), 1);
    CHECK_EQ(rd32((const uint8_t *)fw.res[AGX_FWRES_CFG].va, 0x38), 0); /* the macOS value, not fw1_absent's 1 */
    CHECK_EQ(rd32(t2_entry(&fw, AGX_FWINIT_T2_FLAGS_ROLE1), 4), 1);
    /* the flag region of role 0 follows the 0x790 region without overlap */
    CHECK(fw.t2_off[AGX_FWINIT_T2_FLAGS_ROLE0] >= fw.t2_off[AGX_FWINIT_T2_780] + 0x790);
    agx_fwinit_free(&dev, &fw);
}

TEST(fw1_init_data_without_the_role1_block_is_refused) {
    agx_dev dev = {.os = &f.os};
    struct agx_fwinit fw = make_fw();

    fake_os_init(&f);
    CHECK_EQ(agx_fwinit_alloc(&dev, &fw), AGX_OK);
    fw.params.fw1_present = 1; /* set after the allocation: no role-1 block exists */
    CHECK_EQ(agx_fwinit_init_data(&dev, &fw), AGX_EINVAL);
    agx_fwinit_free(&dev, &fw);
}

TEST(fw1_regions_name_the_types_gfx1_reads_that_the_pio_table_does_not_supply) {
    static const uint32_t want[] = {0, 11, 20, 23, 24, 46, 58, 22, 44, 52, 18, 4, 9, 10, 14, 12, 15};

    for (unsigned i = 0; i < AGX_FW1_REGIONS; i++) {
        const agx_fw1_region *r = &agx_fw1_regions[i];

        CHECK_EQ(r->type, want[i]);
        CHECK(r->n >= 1 && r->n <= AGX_FW1_REGION_MAX_N);
        CHECK_EQ(r->length % 0x4000, 0);
        for (unsigned j = 0; j < r->n; j++)
            CHECK_EQ(r->base[j] % 0x4000, r->type == 46 || r->type == 58 ? 0x3800 : 0); /* the throttle counters sit inside a page */
        for (unsigned k = 0; k < AGX_FW_PIO_REGIONS; k++)
            if (agx_fw_pio_regions[k].size != 0)
                CHECK(agx_fw_pio_regions[k].type != r->type);
    }
    CHECK_EQ(agx_fw1_regions[2].base[1], 0x2303200000ULL);
    CHECK_EQ(agx_fw1_regions[2].n * agx_fw1_regions[2].length, 0x80000); /* F1:0x216a4 writes up to +0x70014 */
    CHECK_EQ(agx_fw1_regions[4].n * agx_fw1_regions[4].length, 0x20000); /* F1:0x2bb74 writes +0x4000 and +length+0x4000 */
}

TEST(fw1_hw_afr_knob_writes_only_hw_plus_0xa8) {
    agx_dev dev = {.os = &f.os};
    struct agx_fwinit fw = make_fw1();
    const uint8_t *hw;

    fake_os_init(&f);
    fw.params.hw_afr = 1;
    CHECK_EQ(agx_fwinit_alloc(&dev, &fw), AGX_OK);
    CHECK_EQ(agx_fwinit_init_data(&dev, &fw), AGX_OK);
    hw = (const uint8_t *)fw.res[AGX_FWRES_T1].va + fw.t1_off[AGX_FWINIT_T1_HW];
    CHECK_EQ(rd32(hw, 0xa8), 1);
    for (unsigned o = 0; o < AGX_FWINIT_T1_HW_BYTES_FW1; o++)
        if (o < 0xa8 || o >= 0xac)
            if (hw[o] != 0) {
                CHECK_EQ(o, 0xffffffffu);
                break;
            }
    agx_fwinit_free(&dev, &fw);
}

/* the analysis notes (not published) round 2: the +0x300 word of the role-1 state block is 0 by default and the knob value otherwise */
TEST(blk0_300_knob_writes_the_0x14898_input_word) {
    for (uint32_t v = 0; v <= 4; v += 4) {
        agx_dev dev = {.os = &f.os};
        struct agx_fwinit fw = make_fw1();

        fake_os_init(&f);
        fw.params.blk0_300 = v;
        CHECK_EQ(agx_fwinit_alloc(&dev, &fw), AGX_OK);
        CHECK_EQ(agx_fwinit_init_data(&dev, &fw), AGX_OK);
        CHECK_EQ(rd32((const uint8_t *)fw.res[AGX_FWRES_T1].va + fw.t1_off[AGX_FWINIT_T1_STATE_ROLE1], 0x300), v); /* the role-1 state block, GFX1 a vendor constant[0x60] */
        agx_fwinit_free(&dev, &fw);
    }
}

TEST(fw1_hw_on_state_knob_writes_only_hw_plus_0xa4) {
    agx_dev dev = {.os = &f.os};
    struct agx_fwinit fw = make_fw1();
    const uint8_t *hw;

    fake_os_init(&f);
    fw.params.hw_on_state = 1; /* the analysis notes (not published): F1:0xf950 power-on state */
    CHECK_EQ(agx_fwinit_alloc(&dev, &fw), AGX_OK);
    CHECK_EQ(agx_fwinit_init_data(&dev, &fw), AGX_OK);
    hw = (const uint8_t *)fw.res[AGX_FWRES_T1].va + fw.t1_off[AGX_FWINIT_T1_HW];
    CHECK_EQ(rd32(hw, 0xa4), 1);
    for (unsigned o = 0; o < AGX_FWINIT_T1_HW_BYTES_FW1; o++)
        if (o < 0xa4 || o >= 0xa8)
            if (hw[o] != 0) {
                CHECK_EQ(o, 0xffffffffu);
                break;
            }
    agx_fwinit_free(&dev, &fw);
}

/* ---- gpu-power-report.md: the GPU idle power-off config words (params.pwr_idle_off) ---- */

TEST(idle_off_writes_the_kext_config_words_only_with_gfx1_and_pwrctl) {
    agx_dev dev = {.os = &f.os};
    struct agx_fwinit a = make_fw1(), b = make_fw1(), z = make_fw1();
    const uint8_t *c;

    a.params.fw1_pwrctl = 1;
    a.params.pwr_idle_off = 1;
    a.params.idle_off_ms = 2;
    a.params.fender_off_ms = 40;
    a.params.early_wake_ms = 5;
    b.params.pwr_idle_off = 1; /* no fw1_pwrctl: role 0 would never send the per-job type 3, nothing written */
    b.params.idle_off_ms = 2;
    z.params.fw1_pwrctl = 1;   /* the default: knob off */
    fake_os_init(&f);
    CHECK_EQ(agx_fwinit_alloc(&dev, &a), AGX_OK);
    CHECK_EQ(agx_fwinit_init_data(&dev, &a), AGX_OK);
    c = a.res[AGX_FWRES_CFG].va;
    CHECK_EQ(rd32(c, 0x30), 1);     /* initPowerAndPerformanceData kext, accel+0x6b8 bit 0 */
    CHECK_EQ(rd32(c, 0x34), 0);     /* smart idle-off stays off */
    CHECK_EQ(rd32(c, 0x9c0), 2);    /* gpu-idle-off-delay-ms */
    CHECK_EQ(rd32(c, 0x9c4), 40);   /* gpu-fender-idle-off-delay-ms */
    CHECK_EQ(rd32(c, 0x9c8), 5);    /* gpu-fw-early-wake-timeout-ms */
    CHECK_EQ(rd32(c, 0x9cc), 0);
    CHECK_EQ(rd64(c, 0x9b0), 0);    /* the accel_115f8 neighbours */
    agx_fwinit_free(&dev, &a);
    fake_os_init(&f);
    CHECK_EQ(agx_fwinit_alloc(&dev, &b), AGX_OK);
    CHECK_EQ(agx_fwinit_init_data(&dev, &b), AGX_OK);
    c = b.res[AGX_FWRES_CFG].va;
    CHECK_EQ(rd32(c, 0x30), 0);
    CHECK_EQ(rd32(c, 0x9c0), 0);
    agx_fwinit_free(&dev, &b);
    fake_os_init(&f);
    CHECK_EQ(agx_fwinit_alloc(&dev, &z), AGX_OK);
    CHECK_EQ(agx_fwinit_init_data(&dev, &z), AGX_OK);
    c = z.res[AGX_FWRES_CFG].va;
    CHECK_EQ(rd32(c, 0x30), 0);
    CHECK_EQ(rd32(c, 0x9c0), 0);
    CHECK_EQ(rd32(c, 0x9c4), 0);
    CHECK_EQ(rd32(c, 0x9c8), 0);
    agx_fwinit_free(&dev, &z);
}

/* ---- power-tails-report.md: the perf-percent table (params.dvfs_perf_pct) and the utilisation server word (params.dvfs_util) ---- */

TEST(perf_pct_and_util_words_only_with_their_knobs) {
    agx_dev dev = {.os = &f.os};
    struct agx_fwinit a = make_fw1(), z = make_fw1();
    static const uint32_t mhz[14] = {0, 338, 618, 796, 904, 979, 1084, 1180, 1232, 1290, 1374, 1446, 1530, 1620};
    const uint8_t *b;

    a.params.perf_n = 14;
    for (unsigned i = 0; i < 14; i++)
        a.params.perf_mhz[i] = z.params.perf_mhz[i] = mhz[i];
    z.params.perf_n = 14;
    a.params.pwr_fill = z.params.pwr_fill = 1;
    a.params.pwr.max_state = z.params.pwr.max_state = 13;
    a.params.pwr.base_pstate = z.params.pwr.base_pstate = 1;
    a.params.pwr.sample_aic_clks = z.params.pwr.sample_aic_clks = 0x30d40;
    a.params.dvfs_perf_pct = 1;
    a.params.dvfs_util = 1;
    fake_os_init(&f);
    CHECK_EQ(agx_fwinit_alloc(&dev, &a), AGX_OK);
    CHECK_EQ(agx_fwinit_init_data(&dev, &a), AGX_OK);
    b = blk0(&a);
    CHECK_EQ(rd32(b, 0x1a24 + 4 * 1), 0);
    CHECK_EQ(rd32(b, 0x1a24 + 4 * 5), 0x42480000u);
    CHECK_EQ(rd32(b, 0x1a24 + 4 * 13), 0x42c80000u);
    CHECK_EQ(rd32(b, 0x27e8), 1);   /* raw 3514.60.8 offset */
    CHECK_EQ(rd32(b, 0x27ec), 1);   /* the existing row 2.78 (old +0x27e8) is untouched */
    agx_fwinit_free(&dev, &a);
    fake_os_init(&f);
    CHECK_EQ(agx_fwinit_alloc(&dev, &z), AGX_OK);
    CHECK_EQ(agx_fwinit_init_data(&dev, &z), AGX_OK);
    b = blk0(&z);
    CHECK_EQ(rd32(b, 0x1a24 + 4 * 13), 0);
    CHECK_EQ(rd32(b, 0x27e8), 0);
    agx_fwinit_free(&dev, &z);
}
