// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "agx_test.h"
#include "fake_os.h"
#include "agx_uat.h"
#include "fake_uat_walk.h"

#define GFX 0x100000000ULL /* test window base; the offsets below are the observed behaviour's GFX-window offsets */
#define PA0 0x800004000ULL /* 16 KiB aligned, below 2^42 */
#define VA(top, pd, pt) ((uint64_t)(top) << 36 | (uint64_t)(pd) << 25 | (uint64_t)(pt) << 14)
#define TABLE_PA(p) ((uint64_t)(uintptr_t)(p) | FAKE_OS_PA_TAG)

static fake_os f;
static struct agx_uat u;
static agx_dev dev;

static void setup(void)
{
    fake_os_init(&f);
    CHECK_EQ(agx_uat_init(&u, &f.os), AGX_OK);
    dev = (agx_dev){.os = &f.os, .gfx_base = GFX, .uat = &u};
}

#define B55 (1ULL << 55)
#define B54 (1ULL << 54)
#define B53 (1ULL << 53)

/* The observation leaf template table, D:1185-1190 (request mcp-20261109-013115): the leaf is (pa & 0x3ffffffc000) | template.
 * (c) is bit-identical to (a), D:1189, D:1192-1195. */
static const struct {
    enum agx_uat_class cls;
    uint64_t bank0, bank1;
    const char *name;
} templates[] = {
    {AGX_UAT_CLASS_FW, 0x0080000000000c0bULL, 0x008000000000040bULL, "(a)"},
    {AGX_UAT_CLASS_FW_NEG, 0x00a0000000000c0bULL, 0x00a000000000040bULL, "(a-neg)"},
    {AGX_UAT_CLASS_SHARED_RW, 0x00c0000000000c43ULL, 0x00c0000000000443ULL, "(b)"},
    {AGX_UAT_CLASS_SHARED_RW_B8, 0x00e0000000000c43ULL, 0x00e0000000000443ULL, "(b')"},
    {AGX_UAT_CLASS_DEVICE, 0x0080000000000c0bULL, 0x008000000000040bULL, "(c)"},
    {AGX_UAT_CLASS_NORMAL, 0x0080000000000c03ULL, 0x0080000000000403ULL, "(d)"},
};

TEST(pte_encode_reproduces_every_kb_template_bank0_and_bank1) {
    for (size_t i = 0; i < sizeof templates / sizeof templates[0]; i++) {
        /* the bare template (pa 0) and with a physical address ORed in */
        CHECK_EQ(agx_uat_pte_encode(0, templates[i].cls, false), templates[i].bank0);
        CHECK_EQ(agx_uat_pte_encode(0, templates[i].cls, true), templates[i].bank1);
        CHECK_EQ(agx_uat_pte_encode(PA0, templates[i].cls, false), PA0 | templates[i].bank0);
        CHECK_EQ(agx_uat_pte_encode(PA0, templates[i].cls, true), PA0 | templates[i].bank1);
        /* the highest valid PA bits survive and nothing reaches bits 58..63 (D:1252) */
        CHECK_EQ(agx_uat_pte_encode(AGX_UAT_PA_MASK, templates[i].cls, false), AGX_UAT_PA_MASK | templates[i].bank0);
        CHECK_EQ(agx_uat_pte_encode(PA0, templates[i].cls, false) >> 56, 0);
    }
}

TEST(pte_class_a_is_class_c_and_bit_55_is_not_bit_63) {
    CHECK_EQ(AGX_UAT_CLASS_DEVICE, AGX_UAT_CLASS_FW); /* D:1189, D:1192-1195 */
    CHECK_EQ(agx_uat_pte_encode(PA0, AGX_UAT_CLASS_FW, false) & (1ULL << 63), 0);
    CHECK(agx_uat_pte_encode(PA0, AGX_UAT_CLASS_FW, false) & (1ULL << 55));
    /* flags 0x108 carry attribute index 2: PTE bit 3 is set in the firmware class (D:1156-1167) */
    CHECK(agx_uat_pte_encode(PA0, AGX_UAT_CLASS_FW, false) & 8);
    CHECK_EQ(agx_uat_pte_encode(PA0, AGX_UAT_CLASS_NORMAL, false) & 0x3c, 0); /* p6 = 0 */
}

TEST(pte_encode_rejects_an_unknown_class) {
    CHECK_EQ(agx_uat_pte_encode(PA0, AGX_UAT_CLASS_COUNT, false), 0);
}

TEST(pte_round_trip_per_class_and_bank) {
    for (size_t i = 0; i < sizeof templates / sizeof templates[0]; i++) {
        for (int bank = 0; bank < 2; bank++) {
            uint64_t pa = 0;
            enum agx_uat_class cls = AGX_UAT_CLASS_COUNT;
            bool bank1 = !bank;

            CHECK(agx_uat_pte_decode(agx_uat_pte_encode(PA0, templates[i].cls, bank), &pa, &cls, &bank1));
            CHECK_EQ(pa, PA0);
            CHECK_EQ(cls, templates[i].cls);
            CHECK_EQ(bank1, bank);
        }
    }
}

TEST(pte_decode_rejects_an_attribute_combination_no_class_produces) {
    uint64_t pa;
    enum agx_uat_class cls;
    bool bank1;

    CHECK(!agx_uat_pte_decode(PA0 | 0xc03 | B55 | B53, &pa, &cls, &bank1)); /* t = 1 with p6 = 0 */
    CHECK(!agx_uat_pte_decode(PA0 | 0xc03 | B55 | 3ULL << 6, &pa, &cls, &bank1));
    CHECK(!agx_uat_pte_decode(PA0 | 0x8000000000000c0bULL, &pa, &cls, &bank1)); /* bit 63 instead of bit 55 */
    CHECK(!agx_uat_pte_decode(PA0 | 0xc0f | B55, &pa, &cls, &bank1));          /* flags 0x10c is unreachable (D:1156-1167) */
}

TEST(pte_encode_rejects_a_pa_outside_the_field) {
    CHECK_EQ(agx_uat_pte_encode(PA0 + 0x100, AGX_UAT_CLASS_FW, false), 0);
    CHECK_EQ(agx_uat_pte_encode(1ULL << 42, AGX_UAT_CLASS_FW, false), 0);
}

TEST(pte_decode_rejects_table_descriptor_and_empty) {
    uint64_t pa;
    enum agx_uat_class cls;
    bool bank1;

    CHECK(!agx_uat_pte_decode(PA0 | 3, &pa, &cls, &bank1));
    CHECK(!agx_uat_pte_decode(0, &pa, &cls, &bank1));
}

TEST(map_writes_the_class_template_into_the_leaf) {
    setup();
    /* the firmware buffers' class: (a) == (c), 0x0080000000000c0b in bank 0 (D:1185, D:1196-1213) */
    CHECK_EQ(agx_uat_map(&u, VA(1, 0, 0), PA0, AGX_UAT_PAGE, AGX_UAT_CLASS_FW), AGX_OK);
    CHECK_EQ(u.leaf[0][1][0][0], PA0 | 0x0080000000000c0bULL);
    CHECK_EQ(agx_uat_map(&u, VA(1, 0, 1), PA0, AGX_UAT_PAGE, AGX_UAT_CLASS_SHARED_RW), AGX_OK);
    CHECK_EQ(u.leaf[0][1][0][1], PA0 | 0x00c0000000000c43ULL);
    CHECK_EQ(agx_uat_map(&u, VA(1, 0, 2), PA0, AGX_UAT_PAGE, AGX_UAT_CLASS_DEVICE), AGX_OK);
    CHECK_EQ(u.leaf[0][1][0][2], u.leaf[0][1][0][0]);
    CHECK_EQ(agx_uat_map(&u, 1ULL << 42 | VA(1, 0, 0), PA0, AGX_UAT_PAGE, AGX_UAT_CLASS_FW), AGX_OK);
    CHECK_EQ(u.leaf[1][1][0][0], PA0 | 0x008000000000040bULL);
}

TEST(map_one_page_lands_in_slot) {
    setup();
    CHECK_EQ(agx_uat_map(&u, VA(5, 7, 9), PA0, AGX_UAT_PAGE, AGX_UAT_CLASS_FW), AGX_OK);
    CHECK_EQ(u.root[0][5], TABLE_PA(u.pde[0][5]) | 3);
    CHECK_EQ(u.root[0][4], 0);
    CHECK_EQ(u.pde[0][5][7], TABLE_PA(u.leaf[0][5][7]) | 3);
    CHECK_EQ(u.pde[0][5][6], 0);
    CHECK_EQ(u.leaf[0][5][7][9], agx_uat_pte_encode(PA0, AGX_UAT_CLASS_FW, false));
    CHECK_EQ(u.leaf[0][5][7][8], 0);
}

TEST(map_bank1_va_walks_the_bank1_root_with_the_bank1_base) {
    setup();
    CHECK_EQ(agx_uat_map(&u, 1ULL << 42 | VA(5, 7, 9), PA0, AGX_UAT_PAGE, AGX_UAT_CLASS_FW), AGX_OK);
    CHECK_EQ(u.leaf[1][5][7][9], agx_uat_pte_encode(PA0, AGX_UAT_CLASS_FW, true));
    CHECK_EQ(u.root[1][5], TABLE_PA(u.pde[1][5]) | 3);
    CHECK_EQ(u.root[0][5], 0); /* bank 0 untouched: the banks have separate roots (D:1270-1273) */
    CHECK(u.pde[0][5] == NULL);
}

TEST(map_across_leaf_table_boundary_allocates_next_table) {
    setup();
    CHECK_EQ(agx_uat_map(&u, VA(0, 0, 2047), PA0, 2 * AGX_UAT_PAGE, AGX_UAT_CLASS_FW), AGX_OK);
    /* GPTBAT, two bank roots, one PDE table with its mirror, two leaf tables */
    CHECK_EQ(f.live_allocs, 7);
    CHECK_EQ(u.leaf[0][0][0][2047], agx_uat_pte_encode(PA0, AGX_UAT_CLASS_FW, false));
    CHECK_EQ(u.leaf[0][0][1][0], agx_uat_pte_encode(PA0 + AGX_UAT_PAGE, AGX_UAT_CLASS_FW, false));
}

TEST(unmap_clears_entries_and_keeps_tables) {
    setup();
    CHECK_EQ(agx_uat_map(&u, VA(2, 3, 4), PA0, 2 * AGX_UAT_PAGE, AGX_UAT_CLASS_FW), AGX_OK);
    CHECK_EQ(agx_uat_unmap(&u, VA(2, 3, 4), 2 * AGX_UAT_PAGE), AGX_OK);
    CHECK_EQ(u.leaf[0][2][3][4], 0);
    CHECK_EQ(u.leaf[0][2][3][5], 0);
    CHECK_EQ(u.pde[0][2][3], TABLE_PA(u.leaf[0][2][3]) | 3);
    CHECK_EQ(f.live_allocs, 6);
}

/* the table walker and the grow-only unmap. The fake PAs are host pointers; the walker compares the bits 41:14 field. */
static void install_record(unsigned ctx)
{
    u.gptbat[2 * ctx] = agx_uat_ttb(&u, ctx);
    u.gptbat[2 * ctx + 1] = agx_uat_ttb1(&u, ctx);
}

TEST(walk_translates_every_class_in_bank_0_and_bank_1) {
    setup();
    f.low_pa = 1;
    install_record(0);
    for (unsigned c = 0; c < AGX_UAT_CLASS_COUNT; c++) {
        /* AU4-4: root index 3 + c, never 2 (bank-1 root entry 2 is the shared-L2 slot the driver does not write) */
        uint64_t va0 = VA(3 + c, 2 + c, 3 + c), va1 = va0 | 1ULL << 42, pa, leaf;
        uint64_t p0 = PA0 + (uint64_t)c * 2 * AGX_UAT_PAGE, p1 = p0 + AGX_UAT_PAGE;

        CHECK_EQ(agx_uat_map(&u, va0, p0, AGX_UAT_PAGE, (enum agx_uat_class)c), AGX_OK);
        CHECK(fake_uat_walk(&u, 0, va0, &pa, &leaf));
        CHECK_EQ(pa, p0);
        CHECK_EQ(leaf, agx_uat_pte_encode(p0, (enum agx_uat_class)c, false));
        CHECK(!fake_uat_walk(&u, 0, va0 + AGX_UAT_PAGE, &pa, &leaf)); /* the next page is not mapped */
        if (agx_uat_slot2_flags((enum agx_uat_class)c) != 0) {
            /* AU4-4: a firmware-visible class maps in bank 1 only through slot 2 (slot2_map_* tests), never in the driver's bank-1 root */
            CHECK_EQ(agx_uat_map(&u, va1, p1, AGX_UAT_PAGE, (enum agx_uat_class)c), AGX_EINVAL);
            CHECK(!fake_uat_walk(&u, 0, va1, &pa, &leaf));
            continue;
        }
        CHECK_EQ(agx_uat_map(&u, va1, p1, AGX_UAT_PAGE, (enum agx_uat_class)c), AGX_OK);
        CHECK(fake_uat_walk(&u, 0, va1 + 0x123, &pa, &leaf)); /* any offset inside the page */
        CHECK_EQ(pa, p1);
        CHECK_EQ(leaf, agx_uat_pte_encode(p1, (enum agx_uat_class)c, true));
    }
    CHECK(!fake_uat_walk(&u, 1, VA(1, 2, 3), NULL, NULL)); /* no record for ctx 1 */
    CHECK(!fake_uat_walk(&u, 0, 1ULL << AGX_UAT_VA_BITS, NULL, NULL));
}

TEST(walk_rejects_a_descriptor_that_names_the_wrong_page) {
    uint64_t pa;

    setup();
    install_record(0);
    CHECK_EQ(agx_uat_map(&u, VA(2, 3, 4), PA0, AGX_UAT_PAGE, AGX_UAT_CLASS_FW), AGX_OK);
    CHECK(fake_uat_walk(&u, 0, VA(2, 3, 4), &pa, NULL));
    u.pde[0][2][3] += AGX_UAT_PAGE; /* the PDE now points one page past the leaf table */
    CHECK(!fake_uat_walk(&u, 0, VA(2, 3, 4), &pa, NULL));
    u.pde[0][2][3] -= AGX_UAT_PAGE;
    u.root[0][2] += AGX_UAT_PAGE;
    CHECK(!fake_uat_walk(&u, 0, VA(2, 3, 4), &pa, NULL));
    u.root[0][2] -= AGX_UAT_PAGE;
    u.gptbat[0] += AGX_UAT_PAGE;
    CHECK(!fake_uat_walk(&u, 0, VA(2, 3, 4), &pa, NULL));
    u.gptbat[0] -= AGX_UAT_PAGE;
    CHECK(fake_uat_walk(&u, 0, VA(2, 3, 4), &pa, NULL));
}

TEST(unmap_refused_while_firmware_live) {
    uint64_t pa;

    setup();
    install_record(0);
    CHECK_EQ(agx_uat_map(&u, VA(2, 3, 4), PA0, 2 * AGX_UAT_PAGE, AGX_UAT_CLASS_FW), AGX_OK);
    u.fw_live = true;
    CHECK_EQ(agx_uat_unmap(&u, VA(2, 3, 4), 2 * AGX_UAT_PAGE), AGX_EUNRESOLVED);
    CHECK(strstr(f.last_log, "unmap refused while the firmware is live") != NULL);
    CHECK(fake_uat_walk(&u, 0, VA(2, 3, 4), &pa, NULL));
    CHECK_EQ(pa, PA0);
    CHECK(fake_uat_walk(&u, 0, VA(2, 3, 5), &pa, NULL));
    CHECK_EQ(pa, PA0 + AGX_UAT_PAGE);
    CHECK_EQ(agx_uat_map(&u, VA(2, 3, 6), PA0, AGX_UAT_PAGE, AGX_UAT_CLASS_FW), AGX_OK); /* growing still works */
    CHECK(fake_uat_walk(&u, 0, VA(2, 3, 6), &pa, NULL));
}

TEST(unmap_works_again_only_before_live) {
    uint64_t pa;

    setup();
    install_record(0);
    CHECK_EQ(agx_uat_map(&u, VA(2, 3, 4), PA0, AGX_UAT_PAGE, AGX_UAT_CLASS_FW), AGX_OK);
    CHECK(!u.fw_live); /* the flag starts clear */
    CHECK_EQ(agx_uat_unmap(&u, VA(2, 3, 4), AGX_UAT_PAGE), AGX_OK);
    CHECK(!fake_uat_walk(&u, 0, VA(2, 3, 4), &pa, NULL));
}

/* Review T3 L-1, carried to grow-only also means no valid leaf is replaced while the firmware is live */
TEST(map_refuses_to_replace_a_valid_leaf_while_firmware_live) {
    uint64_t pa, leaf;
    unsigned allocs;

    setup();
    install_record(0);
    CHECK_EQ(agx_uat_map(&u, VA(2, 3, 5), PA0, AGX_UAT_PAGE, AGX_UAT_CLASS_FW), AGX_OK);
    u.fw_live = true;
    allocs = f.live_allocs;
    /* the mapped page itself, and a range whose middle page is the mapped one: nothing at all is written, not even the free pages */
    CHECK_EQ(agx_uat_map(&u, VA(2, 3, 5), PA0 + 4 * AGX_UAT_PAGE, AGX_UAT_PAGE, AGX_UAT_CLASS_NORMAL), AGX_EUNRESOLVED);
    CHECK(strstr(f.last_log, "refused while the firmware is live") != NULL);
    CHECK_EQ(agx_uat_map(&u, VA(2, 3, 4), PA0 + 4 * AGX_UAT_PAGE, 3 * AGX_UAT_PAGE, AGX_UAT_CLASS_NORMAL), AGX_EUNRESOLVED);
    CHECK(fake_uat_walk(&u, 0, VA(2, 3, 5), &pa, &leaf));
    CHECK_EQ(pa, PA0);
    CHECK_EQ(leaf, agx_uat_pte_encode(PA0, AGX_UAT_CLASS_FW, false)); /* the old translation is intact */
    CHECK(!fake_uat_walk(&u, 0, VA(2, 3, 4), &pa, NULL)); /* the free pages of the refused ranges stayed free */
    CHECK(!fake_uat_walk(&u, 0, VA(2, 3, 6), &pa, NULL));
    CHECK_EQ(f.live_allocs, allocs); /* and no table was allocated for them */
    /* a neighbour of the mapped page, and a range in tables that do not exist yet, still map */
    CHECK_EQ(agx_uat_map(&u, VA(2, 3, 6), PA0 + 8 * AGX_UAT_PAGE, AGX_UAT_PAGE, AGX_UAT_CLASS_FW), AGX_OK);
    CHECK_EQ(agx_uat_map(&u, VA(9, 9, 9), PA0 + 9 * AGX_UAT_PAGE, AGX_UAT_PAGE, AGX_UAT_CLASS_FW), AGX_OK);
    CHECK(fake_uat_walk(&u, 0, VA(2, 3, 6), &pa, NULL));
    CHECK_EQ(pa, PA0 + 8 * AGX_UAT_PAGE);
    /* before the firmware is live the leaf is replaced as before: the guard is part of grow-only, nothing else changes */
    u.fw_live = false;
    CHECK_EQ(agx_uat_map(&u, VA(2, 3, 5), PA0 + 4 * AGX_UAT_PAGE, AGX_UAT_PAGE, AGX_UAT_CLASS_FW), AGX_OK);
    CHECK(fake_uat_walk(&u, 0, VA(2, 3, 5), &pa, NULL));
    CHECK_EQ(pa, PA0 + 4 * AGX_UAT_PAGE);
}

TEST(map_rejects_misaligned_or_out_of_range) {
    setup();
    CHECK_EQ(agx_uat_map(&u, VA(0, 0, 1) + 0x100, PA0, AGX_UAT_PAGE, AGX_UAT_CLASS_FW), AGX_EINVAL);
    CHECK_EQ(agx_uat_map(&u, VA(0, 0, 1), PA0 + 0x100, AGX_UAT_PAGE, AGX_UAT_CLASS_FW), AGX_EINVAL);
    CHECK_EQ(agx_uat_map(&u, 1ULL << AGX_UAT_VA_BITS, PA0, AGX_UAT_PAGE, AGX_UAT_CLASS_FW), AGX_EINVAL);
    CHECK_EQ(agx_uat_map(&u, VA(0, 0, 1), 1ULL << 42, AGX_UAT_PAGE, AGX_UAT_CLASS_FW), AGX_EINVAL);
    CHECK_EQ(f.live_allocs, 3); /* GPTBAT and the two roots only */
}

/* every register read of the UAT block, in order */
static uint64_t uat_reads[32];
static size_t n_uat_reads;

static void log_uat_reg_reads(fake_os *os, uint64_t addr)
{
    if (addr >= GFX + 0xd08000 && addr <= GFX + 0xd08030 && n_uat_reads < 32)
        uat_reads[n_uat_reads++] = addr;
}

TEST(program_writes_kext_order_then_gptbat_record) {
    /* setupMMUConfig steps 5-10 (kb-agx-mmu.md §3.1, D:418-423; D:1241-1243: the zero path is the full kext sequence) */
    const struct fake_os_write want[] = {
        {GFX + 0xd0802c, 0, 32}, /* GPTBAT PA >> 14, filled in below */
        {GFX + 0xd08014, 0x80d8, 32}, {GFX + 0xd08018, 0x80d8, 32},
        {GFX + 0xd0800c, 0, 32}, {GFX + 0xd08010, 0, 32}, {GFX + 0xd0801c, 0, 32},
        {GFX + 0xd08020, 0, 32}, {GFX + 0xd08024, 0, 32}, {GFX + 0xd08028, 0, 32},
        {GFX + 0xd08008, 1, 32}, {GFX + 0xd08004, 0x3ff, 32},
        {GFX + 0xd08000, 1, 32},
    };
    size_t n;

    setup();
    f.on_read = log_uat_reg_reads;
    n_uat_reads = 0;
    CHECK_EQ(agx_uat_program(&dev), AGX_OK);
    const struct fake_os_write *w = fake_os_writes(&f, &n);
    CHECK_EQ(n, 12);
    CHECK_EQ(w[0].addr, want[0].addr);
    CHECK_EQ(w[0].value, (u.gptbat_pa >> 14) & 0x0fffffff);
    for (size_t i = 1; i < n; i++) {
        CHECK_EQ(w[i].addr, want[i].addr);
        CHECK_EQ(w[i].value, want[i].value);
        CHECK_EQ(w[i].width, 32);
    }
    /* the guard read first, then one read-back of the same register after each write, in write order */
    CHECK_EQ(n_uat_reads, 13);
    CHECK_EQ(uat_reads[0], GFX + 0xd08000);
    for (size_t i = 0; i < n; i++)
        CHECK_EQ(uat_reads[i + 1], w[i].addr);
    CHECK_EQ(agx_uat_ttb(&u, 0), (u.root_pa[0] & ~0x3fffULL) | 1);
    CHECK_EQ(agx_uat_ttb(&u, 7), (u.root_pa[0] & ~0x3fffULL) | 7ULL << 48 | 1);
    CHECK_EQ(u.gptbat[0], agx_uat_ttb(&u, AGX_UAT_CTX_FW));
    /* K-05: word 1 names the bank-1 root, not the bank-0 one (D:1263-1264) */
    CHECK_EQ(u.gptbat[1], agx_uat_ttb1(&u, AGX_UAT_CTX_FW));
    CHECK_EQ(u.gptbat[1], (u.root_pa[1] & ~0x3fffULL) | 1);
    CHECK(u.root_pa[1] != u.root_pa[0]);
    CHECK_EQ(agx_uat_ttb1(&u, 7), (u.root_pa[1] & ~0x3fffULL) | 7ULL << 48 | 1);
    CHECK_EQ(u.gptbat[2], 0);
}

/* ---- the iBoot-owned path (0xd08000 != 0): observation, request mcp-20261109-030019, D:1929-2066 ---- */

#define IBOOT_PA 0x900000000ULL /* the PA iBoot put in 0xd0802c: 16 KiB aligned, below 2^42 */
#define IBOOT_REG ((uint32_t)(IBOOT_PA >> 14))
#define CANARY 0xdeadbeef00000000ULL

static uint64_t iboot_table[AGX_UAT_PAGE / 8]; /* the page at IBOOT_PA, as the mapping hook hands it out */
static unsigned map_calls, unmap_calls;
static uint64_t map_pa, map_bytes;
static void *unmapped_va;
static size_t nwrites_at_unmap;
static uint64_t rec_at_unmap[2];
static bool map_fails;

static void *test_map_phys(agx_os *os, uint64_t pa, size_t bytes)
{
    map_calls++;
    map_pa = pa;
    map_bytes = bytes;
    return map_fails ? NULL : iboot_table;
}

/* what a register or the table looks like at the moment the core releases the mapping */
static void test_unmap_phys(agx_os *os, void *va, size_t bytes)
{
    unmap_calls++;
    unmapped_va = va;
    nwrites_at_unmap = f.nwrites;
    rec_at_unmap[0] = iboot_table[0];
    rec_at_unmap[1] = iboot_table[1];
}

/* iBoot's state: MMU enabled, its 0x3680d8 in both bank-config words, its table at IBOOT_PA, no context (D:1993-1999) */
static void setup_owned(void)
{
    setup();
    memset(iboot_table, 0, sizeof iboot_table);
    map_calls = unmap_calls = 0;
    map_pa = map_bytes = 0;
    unmapped_va = NULL;
    nwrites_at_unmap = (size_t)-1;
    rec_at_unmap[0] = rec_at_unmap[1] = 0;
    map_fails = false;
    u.map_phys = test_map_phys;
    u.unmap_phys = test_unmap_phys;
    fake_os_set32(&f, GFX + 0xd08000, 1);
    fake_os_set32(&f, GFX + 0xd08014, 0x3680d8);
    fake_os_set32(&f, GFX + 0xd08018, 0x3680d8);
    fake_os_set32(&f, GFX + 0xd0802c, IBOOT_REG);
    f.on_read = log_uat_reg_reads;
    n_uat_reads = 0;
}

TEST(attach_writes_the_kb_sequence_and_nothing_else) {
    /* D:2051-2057: keep the MMU enabled, adopt the table at 0xd0802c << 14, write the record there, then
     * 0xd08030 = (ctx << 8) | 0 followed by the read-back (D:1982-1988); ctx 0 -> the value 0 */
    setup_owned();
    CHECK_EQ(agx_uat_program(&dev), AGX_OK);
    size_t n;
    const struct fake_os_write *w = fake_os_writes(&f, &n);

    CHECK_EQ(n, 1);
    CHECK_EQ(w[0].addr, GFX + 0xd08030);
    CHECK_EQ(w[0].value, (uint64_t)AGX_UAT_CTX_FW << 8);
    CHECK_EQ(w[0].width, 32);
    /* reads: the guard, the table base, the invalidate read-back; nothing else of the block */
    CHECK_EQ(n_uat_reads, 3);
    CHECK_EQ(uat_reads[0], GFX + 0xd08000);
    CHECK_EQ(uat_reads[1], GFX + 0xd0802c);
    CHECK_EQ(uat_reads[2], GFX + 0xd08030);
    /* one page at the PA iBoot stored (D:1942-1950), mapped once and released once */
    CHECK_EQ(map_calls, 1);
    CHECK_EQ(map_pa, IBOOT_PA);
    CHECK_EQ(map_bytes, AGX_UAT_PAGE);
    CHECK_EQ(unmap_calls, 1);
    CHECK(unmapped_va == iboot_table);
    /* the record (20.3 encoding) is in iBoot's table, and was complete before the unmap and so before the invalidate */
    CHECK_EQ(iboot_table[0], agx_uat_ttb(&u, AGX_UAT_CTX_FW));
    CHECK_EQ(iboot_table[1], agx_uat_ttb1(&u, AGX_UAT_CTX_FW));
    CHECK_EQ(rec_at_unmap[0], iboot_table[0]);
    CHECK_EQ(rec_at_unmap[1], iboot_table[1]);
    CHECK_EQ(nwrites_at_unmap, 0);
}

TEST(attach_leaves_config_root_other_records_and_own_page_alone) {
    setup_owned();
    for (size_t i = 2; i < AGX_UAT_PAGE / 8; i++)
        iboot_table[i] = CANARY | i; /* other contexts: reserved (D:2066), not zeroed (D:1970-1972) */
    CHECK_EQ(agx_uat_program(&dev), AGX_OK);
    for (size_t i = 2; i < AGX_UAT_PAGE / 8; i++)
        CHECK_EQ(iboot_table[i], CANARY | i);
    CHECK_EQ(agx_rd32(&f.os, GFX + 0xd08000), 1);
    CHECK_EQ(agx_rd32(&f.os, GFX + 0xd08014), 0x3680d8);
    CHECK_EQ(agx_rd32(&f.os, GFX + 0xd08018), 0x3680d8);
    CHECK_EQ(agx_rd32(&f.os, GFX + 0xd0802c), IBOOT_REG); /* not repointed at the driver's page (D:2048-2050) */
    CHECK_EQ(u.gptbat[0], 0);                              /* the driver's own GPTBAT is not the one the hardware walks */
    CHECK_EQ(u.gptbat[1], 0);
}

TEST(attach_ctx_n_writes_records_2n_and_the_shifted_invalidate) {
    setup_owned();
    CHECK_EQ(agx_uat_attach(&dev, 5), AGX_OK);
    CHECK_EQ(iboot_table[10], agx_uat_ttb(&u, 5));
    CHECK_EQ(iboot_table[11], agx_uat_ttb1(&u, 5));
    CHECK_EQ(iboot_table[10] >> 48 & 0x7fff, 5); /* ctx in bits 63:48 (D:1263-1264); bit 63 is the fake PA tag */
    CHECK_EQ(iboot_table[0], 0);
    CHECK_EQ(iboot_table[1], 0);
    size_t n;
    const struct fake_os_write *w = fake_os_writes(&f, &n);

    CHECK_EQ(n, 1);
    CHECK_EQ(w[0].addr, GFX + 0xd08030);
    CHECK_EQ(w[0].value, 5u << 8); /* (ctx << 8) | flags 0 */
    CHECK_EQ(agx_uat_attach(&dev, AGX_UAT_NCTX - 1), AGX_OK);
    CHECK_EQ(iboot_table[2 * (AGX_UAT_NCTX - 1)] >> 48 & 0x7fff, AGX_UAT_NCTX - 1);
}

TEST(program_takes_the_attach_path_for_any_nonzero_guard_value) {
    setup_owned();
    fake_os_set32(&f, GFX + 0xd08000, 0x80000000u);
    CHECK_EQ(agx_uat_program(&dev), AGX_OK);
    CHECK_EQ(f.nwrites, 1);
    CHECK_EQ(fake_os_last_write(&f)->addr, GFX + 0xd08030);
    CHECK_EQ(iboot_table[0], agx_uat_ttb(&u, AGX_UAT_CTX_FW));
}

TEST(attach_uses_bits_27_to_0_of_the_table_base_register) {
    setup_owned();
    fake_os_set32(&f, GFX + 0xd0802c, 0xf0000000u | IBOOT_REG);
    CHECK_EQ(agx_uat_program(&dev), AGX_OK);
    CHECK_EQ(map_pa, IBOOT_PA);
}

TEST(program_with_the_mmu_off_never_touches_iboots_table_or_the_phys_hooks) {
    setup_owned();
    fake_os_set32(&f, GFX + 0xd08000, 0);
    fake_os_set32(&f, GFX + 0xd0802c, 0);
    CHECK_EQ(agx_uat_program(&dev), AGX_OK);
    CHECK_EQ(f.nwrites, 12); /* the full kext sequence, as in program_writes_kext_order_then_gptbat_record */
    CHECK_EQ(map_calls, 0);
    CHECK_EQ(unmap_calls, 0);
    for (size_t i = 0; i < 4; i++)
        CHECK_EQ(iboot_table[i], 0);
    CHECK_EQ(u.gptbat[0], agx_uat_ttb(&u, AGX_UAT_CTX_FW));
}

TEST(init_leaves_the_phys_hooks_null_and_attach_without_them_fails_untouched) {
    setup();
    CHECK(u.map_phys == NULL);
    CHECK(u.unmap_phys == NULL);
    fake_os_set32(&f, GFX + 0xd08000, 1);
    fake_os_set32(&f, GFX + 0xd0802c, IBOOT_REG);
    CHECK_EQ(agx_uat_program(&dev), AGX_EINVAL);
    CHECK_EQ(f.nwrites, 0);
    u.map_phys = test_map_phys; /* both are required */
    map_calls = 0;
    CHECK_EQ(agx_uat_program(&dev), AGX_EINVAL);
    CHECK_EQ(map_calls, 0);
    CHECK_EQ(f.nwrites, 0);
}

TEST(attach_rejects_a_context_beyond_the_table) {
    setup_owned();
    CHECK_EQ(agx_uat_attach(&dev, AGX_UAT_NCTX), AGX_EINVAL);
    CHECK_EQ(map_calls, 0);
    CHECK_EQ(f.nwrites, 0);
    dev.uat = NULL;
    CHECK_EQ(agx_uat_attach(&dev, 0), AGX_EINVAL);
}

TEST(attach_with_no_table_base_fails_before_mapping_anything) {
    setup_owned();
    fake_os_set32(&f, GFX + 0xd0802c, 0);
    CHECK_EQ(agx_uat_program(&dev), AGX_EIO);
    CHECK_EQ(map_calls, 0);
    CHECK_EQ(f.nwrites, 0);
    fake_os_set32(&f, GFX + 0xd0802c, 0xf0000000u); /* only bits above the 28-bit field */
    CHECK_EQ(agx_uat_program(&dev), AGX_EIO);
    CHECK_EQ(map_calls, 0);
}

TEST(attach_fails_with_enomem_when_the_table_cannot_be_mapped) {
    setup_owned();
    map_fails = true;
    CHECK_EQ(agx_uat_program(&dev), AGX_ENOMEM);
    CHECK_EQ(map_calls, 1);
    CHECK_EQ(unmap_calls, 0);
    CHECK_EQ(f.nwrites, 0);
}

TEST(attach_treats_a_nonzero_record_as_reserved_and_writes_nothing) {
    for (int word = 0; word < 2; word++) {
        setup_owned();
        iboot_table[word] = 0x1234000000000001ULL;
        CHECK_EQ(agx_uat_program(&dev), AGX_EUNRESOLVED);
        CHECK_EQ(iboot_table[word], 0x1234000000000001ULL);
        CHECK_EQ(iboot_table[1 - word], 0);
        CHECK_EQ(map_calls, 1);
        CHECK_EQ(unmap_calls, 1); /* the mapping is released on this path too */
        CHECK_EQ(f.nwrites, 0);   /* and no invalidate */
    }
}

static void enable_never_sticks(fake_os *os, uint64_t addr)
{
    if (addr == GFX + 0xd08000)
        fake_os_set32(os, addr, 0);
}

TEST(program_fails_when_enable_does_not_read_back) {
    setup();
    f.on_read = enable_never_sticks;
    CHECK_EQ(agx_uat_program(&dev), AGX_EIO);
    CHECK_EQ(fake_os_last_write(&f)->addr, GFX + 0xd08000);
    CHECK_EQ(u.gptbat[0], 0);
}

TEST(tlb_invalidate_is_unresolved_and_writes_nothing) {
    setup();
    CHECK_EQ(agx_uat_program(&dev), AGX_OK);
    size_t before = f.nwrites;
    CHECK_EQ(agx_uat_tlb_invalidate(&dev, 3), AGX_EUNRESOLVED);
    CHECK_EQ(f.nwrites, before);
    CHECK_EQ(agx_uat_tlb_invalidate(&dev, AGX_UAT_NCTX), AGX_EINVAL);
}

/* AU1-10: the SPTM unmap invalidate operands (recon-unk-S5.md 3.1, SPTM vendor monitor code [PROVEN]).
 * Page form  : Xt = asid << 48 | (VA >> 12) & (2^44 - 1)                                     (op 1, vale1osnxs)
 * Range form : Xt = asid << 48 | 1 << 47 | scale << 44 | (units - 1) << 39 | (VA >> 14) & (2^37 - 1)   (op 5, rvale1osnxs)
 *   scale = npages == 2 ? 0 : (bitlen(npages - 1) - 2) / 5, e = 5 * scale + 1, units = ceil(npages / 2^e).
 * 0xf00000000 >> 12 = 0xf00000, >> 14 = 0x3c0000. The encoder is pure and unused by agx_uat_tlb_invalidate. */
TEST(tlbi_one_page_is_vale1_with_va_shift_12) {
    struct agx_tlbi_step s[4];

    CHECK_EQ(agx_uat_tlbi_encode(5, 0xf00000000ULL, 0x4000, s, 4), 1);
    CHECK_EQ(s[0].op, AGX_TLBI_VALE1OSNXS);
    CHECK_EQ(AGX_TLBI_VALE1OSNXS, 1);
    /* asid 5 << 48 = 0x0005000000000000, VA >> 12 = 0xf00000 */
    CHECK_EQ(s[0].xt, 0x0005000000f00000ULL);
}

TEST(tlbi_two_pages_is_range_scale_0_units_1) {
    struct agx_tlbi_step s[4];

    CHECK_EQ(agx_uat_tlbi_encode(0, 0xf00004000ULL, 0x8000, s, 4), 1);
    CHECK_EQ(s[0].op, AGX_TLBI_RVALE1OSNXS);
    CHECK_EQ(AGX_TLBI_RVALE1OSNXS, 5);
    /* npages 2 -> scale 0, e 1, units 1, num 0; 1 << 47 = 0x0000800000000000; VA >> 14 = 0x3c0001 */
    CHECK_EQ(s[0].xt, 0x00008000003c0001ULL);
}

TEST(tlbi_three_pages_use_the_range_form) {
    struct agx_tlbi_step s[4];

    CHECK_EQ(agx_uat_tlbi_encode(1, 0xf00000000ULL, 0xc000, s, 4), 1);
    CHECK_EQ(s[0].op, AGX_TLBI_RVALE1OSNXS);
    /* npages 3: bitlen(2) = 2, scale 0, e 1, units ceil(3 / 2) = 2, num 1 -> 1 << 39 = 0x0000008000000000;
     * asid 1 << 48 = 0x0001000000000000; 1 << 47; VA >> 14 = 0x3c0000 */
    CHECK_EQ(s[0].xt, 0x00018080003c0000ULL);
}

TEST(tlbi_33_pages_scale_0_units_17) {
    struct agx_tlbi_step s[4];

    CHECK_EQ(agx_uat_tlbi_encode(0, 0xf00000000ULL, 33 * 0x4000ULL, s, 4), 1);
    CHECK_EQ(s[0].op, AGX_TLBI_RVALE1OSNXS);
    /* bitlen(32) = 6, scale (6 - 2) / 5 = 0, e 1, units ceil(33 / 2) = 17, num 16 -> 16 << 39 = 0x0000080000000000 */
    CHECK_EQ(s[0].xt, 0x00008800003c0000ULL);
}

TEST(tlbi_64_pages_scale_0_units_32) {
    struct agx_tlbi_step s[4];

    CHECK_EQ(agx_uat_tlbi_encode(0, 0xf00000000ULL, 64 * 0x4000ULL, s, 4), 1);
    /* bitlen(63) = 6, scale 0, e 1, units 32, num 31 -> 31 << 39 = 0x00000f8000000000 */
    CHECK_EQ(s[0].xt, 0x00008f80003c0000ULL);
}

TEST(tlbi_65_pages_scale_1_units_2) {
    struct agx_tlbi_step s[4];

    CHECK_EQ(agx_uat_tlbi_encode(0, 0xf00000000ULL, 65 * 0x4000ULL, s, 4), 1);
    /* bitlen(64) = 7, scale (7 - 2) / 5 = 1, e 6, units ceil(65 / 64) = 2, num 1; 1 << 44 = 0x0000100000000000 */
    CHECK_EQ(s[0].xt, 0x00009080003c0000ULL);
}

TEST(tlbi_a_segment_above_0x200000_pages_is_chunked_and_the_one_page_remainder_uses_the_page_form) {
    struct agx_tlbi_step s[4];

    /* the SPTM loop re-tests bytes < 0x8000 at every iteration (vendor monitor code): chunk 0x200000 pages, then 1 page */
    CHECK_EQ(agx_uat_tlbi_encode(0, 0, 0x200001ULL * 0x4000, s, 4), 2);
    CHECK_EQ(s[0].op, AGX_TLBI_RVALE1OSNXS);
    /* bitlen(0x1fffff) = 21, scale 19 / 5 = 3, e 16, units 32, num 31: 0x800000000000 | 0x300000000000 | 0x0f8000000000, VA 0 */
    CHECK_EQ(s[0].xt, 0x0000bf8000000000ULL);
    CHECK_EQ(s[1].op, AGX_TLBI_VALE1OSNXS);
    /* VA advanced by 0x200000 << 14 = 0x800000000 (2^35); >> 12 = 0x800000 */
    CHECK_EQ(s[1].xt, 0x0000000000800000ULL);
    /* exactly 0x200000 pages is one range step; a remainder of 2 pages is a second range step */
    CHECK_EQ(agx_uat_tlbi_encode(0, 0, 0x200000ULL * 0x4000, s, 4), 1);
    CHECK_EQ(agx_uat_tlbi_encode(0, 0, 0x200002ULL * 0x4000, s, 4), 2);
    CHECK_EQ(s[1].op, AGX_TLBI_RVALE1OSNXS);
    /* npages 2: scale 0, units 1, num 0; VA >> 14 = 0x200000 */
    CHECK_EQ(s[1].xt, 0x0000800000200000ULL);
}

TEST(tlbi_refuses_unaligned_va_partial_page_and_asid_above_0x3f) {
    struct agx_tlbi_step s[4];

    CHECK_EQ(agx_uat_tlbi_encode(0, 0xf00000000ULL, 0x4000, s, 4), 1); /* control */
    CHECK_EQ(agx_uat_tlbi_encode(0x3f, 0xf00000000ULL, 0x4000, s, 4), 1); /* SET_CTX_ID bound, accepted */
    CHECK_EQ(agx_uat_tlbi_encode(0x40, 0xf00000000ULL, 0x4000, s, 4), 0);
    CHECK_EQ(agx_uat_tlbi_encode(0, 0xf00000000ULL + 0x1000, 0x4000, s, 4), 0);   /* va not 16 KiB aligned */
    CHECK_EQ(agx_uat_tlbi_encode(0, 0xf00000000ULL, 0x4001, s, 4), 0);            /* partial page */
    CHECK_EQ(agx_uat_tlbi_encode(0, 0xf00000000ULL, 0x1000, s, 4), 0);
    CHECK_EQ(agx_uat_tlbi_encode(0, 0xf00000000ULL, 0, s, 4), 0);                 /* nothing to invalidate */
    CHECK_EQ(agx_uat_tlbi_encode(0, 0xf00000000ULL, 0x4000, NULL, 4), 0);
}

TEST(tlbi_refuses_when_max_is_too_small_and_writes_no_step) {
    struct agx_tlbi_step s[2];

    s[0].op = (enum agx_tlbi_op)0x77;
    s[0].xt = 0x1234;
    CHECK_EQ(agx_uat_tlbi_encode(0, 0, 0x200001ULL * 0x4000, s, 1), 0); /* needs two steps */
    CHECK_EQ(agx_uat_tlbi_encode(0, 0, 0x4000, s, 0), 0);
    CHECK_EQ((unsigned)s[0].op, 0x77);
    CHECK_EQ(s[0].xt, 0x1234);
    /* AU1-10 review L-1: max exactly equal to the steps needed is accepted (a one-page segment with max 1, two steps with max 2) */
    CHECK_EQ(agx_uat_tlbi_encode(0, 0, 0x4000, s, 1), 1);
    CHECK_EQ(agx_uat_tlbi_encode(0, 0, 0x200001ULL * 0x4000, s, 2), 2);
    /* a segment whose end wraps past 2^64 is refused (the SPTM bounds VA by the context type, not here) */
    CHECK_EQ(agx_uat_tlbi_encode(0, 0 - 0x4000ULL, 0x8000, s, 2), 0);
    CHECK_EQ(agx_uat_tlbi_encode(0, 0x4000, 0 - 0x4000ULL, s, 2), 0);
}

/* AU1-10 review L-2: the VA field masks. VA 0xffffffa000000000: page form (VA >> 12) & (2^44 - 1) = 0xffffa000000 (bits 63:56 of VA dropped
 * after the shift, so they cannot reach the ASID field); range form (VA >> 14) & (2^37 - 1) = 0x1ffe800000, with bit 47 (1 << 47), scale 0,
 * units - 1 = 0 for two pages: 0x0000801ffe800000. */
TEST(tlbi_masks_the_va_field_for_an_upper_half_va) {
    struct agx_tlbi_step s[2];

    CHECK_EQ(agx_uat_tlbi_encode(0, 0xffffffa000000000ULL, 0x4000, s, 2), 1);
    CHECK_EQ(s[0].op, AGX_TLBI_VALE1OSNXS);
    CHECK_EQ(s[0].xt, 0x00000ffffa000000ULL);
    CHECK_EQ(agx_uat_tlbi_encode(0, 0xffffffa000000000ULL, 0x8000, s, 2), 1);
    CHECK_EQ(s[0].op, AGX_TLBI_RVALE1OSNXS);
    CHECK_EQ(s[0].xt, 0x0000801ffe800000ULL);
}

TEST(tlbi_encoder_is_pure_and_tlb_invalidate_stays_unresolved) {
    struct agx_tlbi_step s[2];

    setup();
    CHECK_EQ(agx_uat_program(&dev), AGX_OK);
    size_t before = f.nwrites;
    CHECK_EQ(agx_uat_tlbi_encode(0, 0xf00000000ULL, 0x4000, s, 2), 1);
    CHECK_EQ(f.nwrites, before);
    CHECK_EQ(agx_uat_tlb_invalidate(&dev, 0), AGX_EUNRESOLVED); /* D-11 stays until HWQ-A8 */
}

/* AU2-1: the live SPTM leaf (VR2 Q3, SPTM vendor monitor code, 0xb9008-0xb9080, 0xb9a98-0xb9ab4, table bytes at SPTM file 0x168d0 [PROVEN]):
 *   leaf = (pa & field) | aw | ((T >> 2) & 3) << 6 | (T & 3) << 53 | 1 << 10 | (ng ? 1 << 11 : 0) | 1 << 55
 *   aw = 7 if flags bit 2, else 0xb if flags bit 3, else 3;  idx = (f & 3) << 2 | ((f >> 9) & 1) << 1 | ((f >> 8) & 1)
 *   T = {00 08 09 0a 04 01 ff ff 05 ff 02 ff 06 07 ff 03}; refused: f & 0xfff0fcf0, or T[idx] == 0xff.
 * The driver's bank rule: ng = !bank1 (Ruling VR2 3). Literals below are re-derived from that formula next to each CHECK. */
#define LIVE_PA 0x812344000ULL /* 16 KiB aligned, below 2^42 */

static uint64_t live(uint64_t pa, uint32_t flags, bool bank1)
{
    uint64_t v = 0xdeadbeefdeadbeefULL;

    CHECK_EQ(agx_uat_pte_live(pa, flags, bank1, &v), AGX_OK);
    return v;
}

TEST(pte_live_reproduces_template_b_for_flags_3) {
    /* flags 3: idx = 3 << 2 = 12, T = 0x06 -> AP (6 >> 2) & 3 = 1 (bit 6), T & 3 = 2 (bit 54); aw = 3 (no bit 2/3);
     * 0x3 | 0x40 | 1 << 54 | 0x400 | 1 << 55 = 0x00c0000000000443, bank 0 adds nG (0x800) -> 0x...c43 */
    CHECK_EQ(live(LIVE_PA, 3, false), LIVE_PA | 0x00c0000000000c43ULL);
    CHECK_EQ(live(LIVE_PA, 3, true), LIVE_PA | 0x00c0000000000443ULL);
    CHECK_EQ(live(LIVE_PA, 3, false), agx_uat_pte_encode(LIVE_PA, AGX_UAT_CLASS_SHARED_RW, false));
    CHECK_EQ(live(LIVE_PA, 3, true), agx_uat_pte_encode(LIVE_PA, AGX_UAT_CLASS_SHARED_RW, true));
}

TEST(pte_live_reproduces_template_a_and_c_for_flags_8) {
    /* flags 8: idx 0, T = 0 -> no AP, no bits 54:53; aw = 0xb (bit 3); 0xb | 0x400 | 1 << 55 = 0x008000000000040b */
    CHECK_EQ(live(LIVE_PA, 8, false), LIVE_PA | 0x0080000000000c0bULL);
    CHECK_EQ(live(LIVE_PA, 8, true), LIVE_PA | 0x008000000000040bULL);
    CHECK_EQ(live(LIVE_PA, 8, false), agx_uat_pte_encode(LIVE_PA, AGX_UAT_CLASS_FW, false)); /* (a) */
    CHECK_EQ(live(LIVE_PA, 8, true), agx_uat_pte_encode(LIVE_PA, AGX_UAT_CLASS_DEVICE, true)); /* (c) == (a) */
}

TEST(pte_live_reproduces_template_d_for_flags_0) {
    /* flags 0: idx 0, T = 0, aw = 3: 0x3 | 0x400 | 1 << 55 = 0x0080000000000403 */
    CHECK_EQ(live(LIVE_PA, 0, false), LIVE_PA | 0x0080000000000c03ULL);
    CHECK_EQ(live(LIVE_PA, 0, true), LIVE_PA | 0x0080000000000403ULL);
    CHECK_EQ(live(LIVE_PA, 0, false), agx_uat_pte_encode(LIVE_PA, AGX_UAT_CLASS_NORMAL, false));
    CHECK_EQ(live(LIVE_PA, 0, true), agx_uat_pte_encode(LIVE_PA, AGX_UAT_CLASS_NORMAL, true));
}

TEST(pte_live_flags_0x108_and_0x100_set_bit_7_unlike_templates_a_and_d) {
    /* flags 0x108: idx = (0 << 2) | 0 | 1 = 1, T = 0x08 -> AP (8 >> 2) & 3 = 2 (bit 7), T & 3 = 0; aw = 0xb:
     * 0xb | 0x80 | 0x400 | 0x800 | 1 << 55 = 0x0080000000000c8b. flags 0x100: same idx and T, aw = 3 -> 0x...c83. This pins the open
     * difference to templates (a) 0x...c0b and (d) 0x...c03 (no AP bit); it changes no template. */
    CHECK_EQ(live(0, 0x108, false), 0x0080000000000c8bULL);
    CHECK_EQ(live(0, 0x100, false), 0x0080000000000c83ULL);
    CHECK(live(0, 0x108, false) != agx_uat_pte_encode(0, AGX_UAT_CLASS_FW, false));
    CHECK(live(0, 0x100, false) != agx_uat_pte_encode(0, AGX_UAT_CLASS_NORMAL, false));
    CHECK(live(0, 0x108, false) & 0x80);
    CHECK(live(0, 0x100, false) & 0x80);
    CHECK(!(agx_uat_pte_encode(0, AGX_UAT_CLASS_FW, false) & 0x80));
    CHECK(!(agx_uat_pte_encode(0, AGX_UAT_CLASS_NORMAL, false) & 0x80));
}

TEST(pte_live_flags_7_equals_class_fw_mmio_both_banks) {
    /* flags 7: idx = 3 << 2 = 12, T = 0x06 (bit 6, bit 54), aw = 7 (bit 2 wins): 0x7 | 0x40 | 1 << 54 | 0x400 | 1 << 55 =
     * 0x00c0000000000447; bank 0 adds 0x800 -> 0x00c0000000000c47 */
    CHECK_EQ(live(LIVE_PA, 7, false), LIVE_PA | 0x00c0000000000c47ULL);
    CHECK_EQ(live(LIVE_PA, 7, true), LIVE_PA | 0x00c0000000000447ULL);
    CHECK_EQ(agx_uat_pte_encode(LIVE_PA, AGX_UAT_CLASS_FW_MMIO, false), LIVE_PA | 0x00c0000000000c47ULL);
    CHECK_EQ(agx_uat_pte_encode(LIVE_PA, AGX_UAT_CLASS_FW_MMIO, true), LIVE_PA | 0x00c0000000000447ULL);
    CHECK_EQ(live(LIVE_PA, 7, false), agx_uat_pte_encode(LIVE_PA, AGX_UAT_CLASS_FW_MMIO, false));
    CHECK_EQ(live(LIVE_PA, 7, true), agx_uat_pte_encode(LIVE_PA, AGX_UAT_CLASS_FW_MMIO, true));
    CHECK_EQ(agx_uat_pte_encode(0, AGX_UAT_CLASS_FW_MMIO, true), 0x00c0000000000447ULL); /* the AGXUAT value, Q1 2.6 */
}

TEST(pte_live_flags_5_differs_from_fw_mmio_only_in_bit_54) {
    /* flags 5: idx = 1 << 2 = 4, T = 0x04 -> AP 1 (bit 6), T & 3 = 0 (no bit 54); aw = 7: 0x0080000000000447 (bank 1) */
    CHECK_EQ(live(LIVE_PA, 5, true), LIVE_PA | 0x0080000000000447ULL);
    CHECK_EQ(live(LIVE_PA, 5, false), LIVE_PA | 0x0080000000000c47ULL);
    CHECK_EQ(live(LIVE_PA, 5, false) ^ agx_uat_pte_encode(LIVE_PA, AGX_UAT_CLASS_FW_MMIO, false), B54);
    CHECK_EQ(live(LIVE_PA, 5, true) ^ agx_uat_pte_encode(LIVE_PA, AGX_UAT_CLASS_FW_MMIO, true), B54);
}

TEST(pte_live_refuses_idx_6_7_9_11_14_and_flags_outside_0x000f030f) {
    /* idx = (f & 3) << 2 | ((f >> 9) & 1) << 1 | ((f >> 8) & 1): 0x201 -> 4|2|0 = 6, 0x301 -> 7, 0x102 -> 8|0|1 = 9,
     * 0x302 -> 11, 0x203 -> 12|2 = 14; T[6, 7, 9, 11, 14] = 0xff. 0x10, 0x400, 0x100000 have bits outside 0x000f030f. */
    static const uint32_t bad[] = {0x201, 0x301, 0x102, 0x302, 0x203, 0x10, 0x400, 0x100000};

    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        for (int bank = 0; bank < 2; bank++) {
            uint64_t v = 0x1234567890abcdefULL;

            CHECK_EQ(agx_uat_pte_live(LIVE_PA, bad[i], bank, &v), AGX_EINVAL);
            CHECK_EQ(v, 0x1234567890abcdefULL);
        }
    }
    /* the bits 16..19 are inside the mask and do not enter idx or aw: they are accepted [PROVEN by the SPTM listing 0xb9008-0xb9080 (VR2 Q3):
     * MAP_BEGIN accepts 0x000f030f, and only bits 0-3, 8 and 9 of the flags word are read afterwards, with no later write that uses bits 16..19] */
    CHECK_EQ(live(LIVE_PA, 0x10007, true), live(LIVE_PA, 7, true));
}

/* AU2-1 review L-1 (folded into AU3-1, which compares the kext flags through agx_uat_pte_live): the parts of the composition the first nine
 * tests left unpinned, from the literal table bytes at SPTM file 0x168d0 and the bit placement of 0xb8fbc-0xb8fdc, 0xb9a98-0xb9ab4 (VR2 Q3 [PROVEN]). */
TEST(pte_live_pins_bit_53_bit_54_aw_priority_and_every_table_entry) {
    static const uint8_t T[16] = {0x00, 0x08, 0x09, 0x0a, 0x04, 0x01, 0xff, 0xff, 0x05, 0xff, 0x02, 0xff, 0x06, 0x07, 0xff, 0x03};

    /* bit 53 (T & 1) and bits 54:53 = 3: templates (a-neg) and (b') */
    CHECK_EQ(live(0, 0x109, false), 0x00a0000000000c0bULL);
    CHECK_EQ(live(0, 0x109, true), 0x00a000000000040bULL);
    CHECK_EQ(live(0, 0x103, false), 0x00e0000000000c43ULL);
    CHECK_EQ(live(0, 0x103, true), 0x00e0000000000443ULL);
    CHECK_EQ(live(0, 0x109, false), agx_uat_pte_encode(0, AGX_UAT_CLASS_FW_NEG, false));
    CHECK_EQ(live(0, 0x103, true), agx_uat_pte_encode(0, AGX_UAT_CLASS_SHARED_RW_B8, true));
    /* aw: bit 2 wins over bit 3 (flags 0xc, 0xf), bit 3 alone is 0xb, neither is 3 */
    CHECK_EQ(live(0, 0xc, false), 0x0080000000000c07ULL);
    CHECK_EQ(live(0, 0xf, true), 0x00c0000000000447ULL);
    CHECK_EQ(live(0, 0x8, true) & 0xf, 0xb);
    CHECK_EQ(live(0, 0x0, true) & 0xf, 0x3);
    /* every idx 0..15: flags with the bits that form idx, aw = 3, both banks, against the table bytes */
    for (unsigned idx = 0; idx < 16; idx++) {
        uint32_t f = (idx >> 2 & 3) | (idx >> 1 & 1) << 9 | (idx & 1) << 8;

        for (int bank = 0; bank < 2; bank++) {
            uint64_t v = 0x1234567890abcdefULL;
            agx_status st = agx_uat_pte_live(0, f, bank, &v);

            if (T[idx] == 0xff) {
                CHECK_EQ(st, AGX_EINVAL);
                CHECK_EQ(v, 0x1234567890abcdefULL);
            } else {
                CHECK_EQ(st, AGX_OK);
                CHECK_EQ(v, 3ULL | (uint64_t)(T[idx] >> 2 & 3) << 6 | (uint64_t)(T[idx] & 3) << 53 | 0x400 | (bank ? 0 : 0x800) | 1ULL << 55);
            }
        }
    }
}

TEST(pte_live_rejects_pa_outside_mask) {
    uint64_t v = 0x1234567890abcdefULL;

    CHECK_EQ(agx_uat_pte_live(LIVE_PA + 0x100, 7, false, &v), AGX_EINVAL); /* not 16 KiB aligned */
    CHECK_EQ(agx_uat_pte_live(1ULL << 42, 7, false, &v), AGX_EINVAL);
    CHECK_EQ(agx_uat_pte_live(LIVE_PA, 7, false, NULL), AGX_EINVAL);
    CHECK_EQ(v, 0x1234567890abcdefULL);
    CHECK_EQ(live(AGX_UAT_PA_MASK, 7, false), AGX_UAT_PA_MASK | 0x00c0000000000c47ULL); /* the highest valid PA bits survive */
}

TEST(pte_decode_recognises_fw_mmio) {
    uint64_t pa;
    enum agx_uat_class cls;
    bool bank1;

    for (int bank = 0; bank < 2; bank++) {
        pa = 0;
        cls = AGX_UAT_CLASS_COUNT;
        bank1 = !bank;
        CHECK(agx_uat_pte_decode(agx_uat_pte_encode(LIVE_PA, AGX_UAT_CLASS_FW_MMIO, bank), &pa, &cls, &bank1));
        CHECK_EQ(pa, LIVE_PA);
        CHECK_EQ(cls, AGX_UAT_CLASS_FW_MMIO);
        CHECK_EQ(bank1, bank);
        CHECK(agx_uat_pte_decode(live(LIVE_PA, 7, bank), &pa, &cls, &bank1));
        CHECK_EQ(cls, AGX_UAT_CLASS_FW_MMIO);
    }
    /* a neighbour stays unrecognised: flags 5 (no bit 54) is not a class */
    CHECK(!agx_uat_pte_decode(live(LIVE_PA, 5, true), &pa, &cls, &bank1));
}

/* AU3-1: the kext's firmware-mapping flags (AGXSecureMemoryMap::init + getUATOptions + mapInThisGart post-masks, VR3 Q1) */
static uint32_t kflags(uint64_t o, uint64_t va, unsigned dir)
{
    uint32_t f = 0xdeadbeefu;

    CHECK_EQ(agx_uat_kext_flags(o, va, 0x14, dir, &f), AGX_OK);
    return f;
}

TEST(kext_flags_region17_is_7) {
    /* createFWPIOMapping -> createFWGPUMapping(md, 1, 10), md direction 3: range 10 -> m = 0x10 (p3 = 1); the VA is in the negative band
     * (p6' = 1, base 3) and under the < 5 test of the second window: 3 | 4 = 7 (VR3 Q1 vector 1 [PROVEN by replay]) */
    CHECK_EQ(kflags(0x0000000a00000007ULL, 0xfffffc2180000000ULL, 3), 0x7);
}

TEST(kext_flags_fw_buffers_range8_is_9_for_every_direction) {
    /* createFWGPUMapping(md, 0, 8): o = 0x0000010800000005; range 8 gives p3 = 1, o bit 40 gives p4 = 1: base 1 (p6' = 1) | 8 (the VA is
     * outside the < 5 window, p5 = 0) = 9; direction 2 clears bits 1 and 9 only (VR3 Q1 vector 2 [PROVEN by replay]) */
    for (unsigned dir = 1; dir <= 3; dir++)
        CHECK_EQ(kflags(0x0000010800000005ULL, 0xfffffc2000000000ULL, dir), 0x9);
}

TEST(kext_flags_range9_dir3_is_3_and_dir2_is_1) {
    /* range 9 with o bit 39 clear -> p3 = 1; p6' = 1 from the band, p4 = 0 -> base 3, p5 = 1 (o bit 41) -> no |8; direction 2 sets p4 = 1
     * (m |= 8) and so base 1 (VR3 Q1 vector 3 [PROVEN by replay]) */
    CHECK_EQ(kflags(0x0000020900000007ULL, 0xfffffc20c0000000ULL, 3), 0x3);
    CHECK_EQ(kflags(0x0000020900000007ULL, 0xfffffc20c0000000ULL, 2), 0x1);
}

TEST(kext_flags_makefwmapping_four_cases) {
    /* allocateSharedData -> makeFWMapping (agx kext code): the four (perm, caching) option words (VR3 Q1 vectors 4-7 [PROVEN by replay]) */
    const uint64_t va = 0xfffffc2000004000ULL, va9 = 0xfffffc20c0004000ULL;

    CHECK_EQ(kflags(0x0000000800000084ULL, va, 3), 0xb); /* perm 1, caching 0 */
    CHECK_EQ(kflags(0x0000000800000084ULL, va, 2), 0x9); /* md direction 2 turns 0xb into 0x9 */
    CHECK_EQ(kflags(0x0000010800000084ULL, va, 3), 0x9); /* perm 0, caching 0 */
    CHECK_EQ(kflags(0x0000010800000084ULL, va, 2), 0x9);
    CHECK_EQ(kflags(0x0000020900000084ULL, va9, 3), 0x3); /* perm 1, caching 1: class (b) flags */
    CHECK_EQ(kflags(0x0000020900000084ULL, va9, 2), 0x1);
    CHECK_EQ(kflags(0x0000030900000084ULL, va9, 3), 0x1); /* perm 0, caching 1 */
    CHECK_EQ(kflags(0x0000030900000084ULL, va9, 2), 0x1);
}

TEST(kext_flags_refuses_remap_branch_and_range_e_and_bad_dir) {
    uint32_t f = 0x5a5a5a5aU;

    /* options bit 39 set and bit 48 clear: the remap branch, not modelled */
    CHECK_EQ(agx_uat_kext_flags(0x0000008000000000ULL | 0x800000000ULL, 0xfffffc2000000000ULL, 0x14, 3, &f), AGX_EINVAL);
    CHECK_EQ(agx_uat_kext_flags(0x0000008000000000ULL, 0xfffffc2000000000ULL, 0x14, 3, &f), AGX_EINVAL);
    /* range nibble 0xe: not modelled */
    CHECK_EQ(agx_uat_kext_flags(0xe00000000ULL, 0xfffffc2000000000ULL, 0x14, 3, &f), AGX_EINVAL);
    CHECK_EQ(agx_uat_kext_flags(0x0000010800000005ULL, 0xfffffc2000000000ULL, 0x14, 0, &f), AGX_EINVAL);
    CHECK_EQ(agx_uat_kext_flags(0x0000010800000005ULL, 0xfffffc2000000000ULL, 0x14, 4, &f), AGX_EINVAL);
    CHECK_EQ(agx_uat_kext_flags(0x0000010800000005ULL, 0xfffffc2000000000ULL, 0x14, 3, NULL), AGX_EINVAL);
    CHECK_EQ(f, 0x5a5a5a5aU); /* untouched on every refusal */
    /* bit 39 together with bit 48 is not the remap branch (the range-8/9 rule then clears m bit 4 and the encoder runs); f == 0x10b */
    CHECK_EQ(agx_uat_kext_flags(0x0001008000000005ULL | 0x800000000ULL, 0xfffffc2000000000ULL, 0x15, 3, &f), AGX_OK);
    CHECK_EQ(f, 0x10b);
}

/* AU3-1 review L-1: values derived from the PROVEN getUATOptions/init arithmetic (not kext replay vectors) */
static uint32_t kflags_b(uint64_t o, uint64_t va, uint8_t b, unsigned dir)
{
    uint32_t f = 0xdeadbeefu;

    CHECK_EQ(agx_uat_kext_flags(o, va, b, dir, &f), AGX_OK);
    return f;
}

TEST(kext_flags_derived_bit39_range_b_and_band_edges) {
    /* bit 39 + bit 48: m bit 4 cleared, p3 = 0, 0x100 added */
    CHECK_EQ(kflags_b(0x0001008800000005ULL, 0xfffffc2000000000ULL, 0x15, 3), 0x10b);
    /* range 0xb sets p3 */
    CHECK_EQ(kflags_b(0x0000000b00000000ULL, 0xfffffc2000000000ULL, 0x15, 3), 0xb);
    /* the < 5 window: (va + 0x3de80000000) >> 22 is 4 vs 5 */
    CHECK_EQ(kflags_b(0x0000000a00000007ULL, 0xfffffc21813fc000ULL, 0x15, 3), 0x7);
    CHECK_EQ(kflags_b(0x0000000a00000007ULL, 0xfffffc2181400000ULL, 0x15, 3), 0xb);
    /* both edges of the p6 band [0xfffffc1fffe00000, 0xfffffc2185400000) */
    CHECK_EQ(kflags_b(0, 0xfffffc21853fc000ULL, 0x15, 3), 0x10b);
    CHECK_EQ(kflags_b(0, 0xfffffc2185400000ULL, 0x15, 3), 0x108);
    CHECK_EQ(kflags_b(0, 0xfffffc1fffe00000ULL, 0x15, 3), 0x10b);
    CHECK_EQ(kflags_b(0, 0xfffffc1fffdfc000ULL, 0x15, 3), 0x108);
}

TEST(kext_flags_p3_clear_with_bit9_is_unresolved) {
    uint32_t f = 0x5a5a5a5aU;

    /* options 0x3: range 5 (0 -> 5), m = 0, so p3 = 0 and u |= 0x300 (b & 1 clear) carries bit 9, which depends on the unread gart gate
     * (mapInThisGart 0xbece38-0xbece40, VR3 Q1 open item 2) */
    CHECK_EQ(agx_uat_kext_flags(0x0000000000000003ULL, 0x1000000000ULL, 0x14, 3, &f), AGX_EUNRESOLVED);
    CHECK_EQ(f, 0x5a5a5a5aU);
    /* b & 1 set gives 0x100 only: no bit 9, so the value is returned (base 0 | 8 | 0x100) */
    CHECK_EQ(agx_uat_kext_flags(0x0000000000000003ULL, 0x1000000000ULL, 0x15, 3, &f), AGX_OK);
    CHECK_EQ(f, 0x108);
    /* direction 2 clears bits 1 and 9 after the call: 0x308 becomes 0x108, no bit 9 is left, so no stop */
    CHECK_EQ(agx_uat_kext_flags(0x0000000000000003ULL, 0x1000000000ULL, 0x14, 2, &f), AGX_OK);
    CHECK_EQ(f, 0x108);
}

TEST(class_fwbuf_ro_and_rw_leaves_both_banks) {
    CHECK_EQ(agx_uat_pte_encode(LIVE_PA, AGX_UAT_CLASS_FWBUF_RO, false), 0x0080000812344c4bULL);
    CHECK_EQ(agx_uat_pte_encode(LIVE_PA, AGX_UAT_CLASS_FWBUF_RO, true), 0x008000081234444bULL);
    CHECK_EQ(agx_uat_pte_encode(LIVE_PA, AGX_UAT_CLASS_FWBUF_RW, false), 0x00c0000812344c4bULL);
    CHECK_EQ(agx_uat_pte_encode(LIVE_PA, AGX_UAT_CLASS_FWBUF_RW, true), 0x00c000081234444bULL);
    CHECK_EQ(agx_uat_pte_encode(0, AGX_UAT_CLASS_FWBUF_RO, false), 0x0080000000000c4bULL); /* VR3 leaf.py, SPTM table 0x168d0 */
    CHECK_EQ(agx_uat_pte_encode(0, AGX_UAT_CLASS_FWBUF_RW, true), 0x00c000000000044bULL);
}

TEST(class_fwbuf_equal_pte_live_of_flags_9_and_b) {
    for (int bank = 0; bank < 2; bank++) {
        CHECK_EQ(live(LIVE_PA, 0x9, bank), agx_uat_pte_encode(LIVE_PA, AGX_UAT_CLASS_FWBUF_RO, bank));
        CHECK_EQ(live(LIVE_PA, 0xb, bank), agx_uat_pte_encode(LIVE_PA, AGX_UAT_CLASS_FWBUF_RW, bank));
    }
    /* and the flags the kext computes for the firmware buffers land on them */
    CHECK_EQ(live(LIVE_PA, kflags(0x0000010800000005ULL, 0xfffffc2000000000ULL, 3), false),
             agx_uat_pte_encode(LIVE_PA, AGX_UAT_CLASS_FWBUF_RO, false));
    CHECK_EQ(live(LIVE_PA, kflags(0x0000000800000084ULL, 0xfffffc2000004000ULL, 3), true),
             agx_uat_pte_encode(LIVE_PA, AGX_UAT_CLASS_FWBUF_RW, true));
}

TEST(class_fw_a_matches_no_kext_firmware_flags) {
    /* R-VR3-1: the driver's class (a) (flags 0x8, 0x...c0b) is none of the flags the decoded kext firmware paths produce */
    static const uint32_t kext[] = {0x1, 0x3, 0x7, 0x9, 0xb};

    for (size_t i = 0; i < sizeof kext / sizeof kext[0]; i++) {
        for (int bank = 0; bank < 2; bank++)
            CHECK(agx_uat_pte_encode(LIVE_PA, AGX_UAT_CLASS_FW, bank) != live(LIVE_PA, kext[i], bank));
    }
}

TEST(gpu_rw_class_is_the_sptm_leaf_of_flags_0x308) {
    /* range-6 mappings of the GPU task: flags 0x308 -> idx 3, T = 0xa: AP bit 7, bit 54; aw = 0xb */
    CHECK_EQ(agx_uat_pte_encode(0, AGX_UAT_CLASS_GPU_RW, false), 0x00c0000000000c8bULL);
    CHECK_EQ(agx_uat_pte_encode(0, AGX_UAT_CLASS_GPU_RW, true), 0x00c000000000048bULL);
    CHECK_EQ(agx_uat_pte_encode(LIVE_PA, AGX_UAT_CLASS_GPU_RW, false), live(LIVE_PA, 0x308, false));
    CHECK_EQ(agx_uat_slot2_flags(AGX_UAT_CLASS_GPU_RW), 0);
    CHECK_EQ(agx_uat_pte_encode(LIVE_PA + 0x100, AGX_UAT_CLASS_GPU_RW, false), 0);
}

TEST(gpu_rw_cached_class_is_flags_0x300_attrindx_0) {
    /* CACHEMAP: flags 0x300 = 0x308 without bit 3: the same SPTM permission index (0xa: AP bit 7, bit 54), aw 3 (AttrIndx 0) instead of 0xb (AttrIndx 2) */
    CHECK_EQ(agx_uat_pte_encode(0, AGX_UAT_CLASS_GPU_RW_CACHED, false), 0x00c0000000000c83ULL);
    CHECK_EQ(agx_uat_pte_encode(0, AGX_UAT_CLASS_GPU_RW_CACHED, true), 0x00c0000000000483ULL);
    CHECK_EQ(agx_uat_pte_encode(LIVE_PA, AGX_UAT_CLASS_GPU_RW_CACHED, false), live(LIVE_PA, 0x300, false));
    for (int bank = 0; bank < 2; bank++) {
        uint64_t u = agx_uat_pte_encode(LIVE_PA, AGX_UAT_CLASS_GPU_RW, bank), c = agx_uat_pte_encode(LIVE_PA, AGX_UAT_CLASS_GPU_RW_CACHED, bank);
        uint64_t pa = 0;
        enum agx_uat_class cls = AGX_UAT_CLASS_COUNT;
        bool b1 = !bank;

        CHECK_EQ(u ^ c, 8); /* only the not-cacheable bit: AttrIndx 2 -> 0, permission bits equal */
        CHECK_EQ(u >> 2 & 7, 2);
        CHECK_EQ(c >> 2 & 7, 0);
        CHECK(agx_uat_pte_decode(c, &pa, &cls, &b1));
        CHECK_EQ(cls, AGX_UAT_CLASS_GPU_RW_CACHED);
        CHECK_EQ(b1, bank);
        CHECK(agx_uat_pte_decode(u, &pa, &cls, &b1) && cls == AGX_UAT_CLASS_GPU_RW);
    }
    CHECK_EQ(agx_uat_pte_encode(LIVE_PA + 0x100, AGX_UAT_CLASS_GPU_RW_CACHED, false), 0);
    CHECK_EQ(AGX_UAT_CLASS_GPU_RW + 1, AGX_UAT_CLASS_GPU_RW_CACHED); /* appended, earlier values unchanged */
    CHECK_EQ(AGX_UAT_CLASS_GPU_RW_CACHED + 1, AGX_UAT_CLASS_COUNT);
}

TEST(pte_decode_recognises_fwbuf_classes) {
    static const enum agx_uat_class cl[] = {AGX_UAT_CLASS_FWBUF_RO, AGX_UAT_CLASS_FWBUF_RW};

    for (size_t i = 0; i < 2; i++) {
        for (int bank = 0; bank < 2; bank++) {
            uint64_t pa = 0;
            enum agx_uat_class cls = AGX_UAT_CLASS_COUNT;
            bool bank1 = !bank;

            CHECK(agx_uat_pte_decode(agx_uat_pte_encode(LIVE_PA, cl[i], bank), &pa, &cls, &bank1));
            CHECK_EQ(pa, LIVE_PA);
            CHECK_EQ(cls, cl[i]);
            CHECK_EQ(bank1, bank);
        }
    }
    CHECK(AGX_UAT_CLASS_FWBUF_RW < AGX_UAT_CLASS_COUNT);
    CHECK_EQ(AGX_UAT_CLASS_FW_MMIO + 1, AGX_UAT_CLASS_FWBUF_RO); /* appended after FW_MMIO, earlier values unchanged */
}

/* Final review L-8 (T14 L-1): a gpu_va, pa or len whose sum wraps past 2^64 must not pass the range checks. */
TEST(map_and_unmap_refuse_a_range_that_wraps_past_2_64) {
    setup();
    CHECK_EQ(agx_uat_map(&u, 0 - AGX_UAT_PAGE, PA0, 2 * AGX_UAT_PAGE, AGX_UAT_CLASS_FW), AGX_EINVAL);
    CHECK_EQ(agx_uat_map(&u, VA(0, 0, 1), 0 - AGX_UAT_PAGE, 2 * AGX_UAT_PAGE, AGX_UAT_CLASS_FW), AGX_EINVAL);
    CHECK_EQ(agx_uat_map(&u, VA(0, 0, 1), PA0, 0 - AGX_UAT_PAGE, AGX_UAT_CLASS_FW), AGX_EINVAL);
    CHECK_EQ(agx_uat_map(&u, VA(0, 0, 1), 2 * AGX_UAT_PAGE, 0 - AGX_UAT_PAGE, AGX_UAT_CLASS_FW), AGX_EINVAL);
    CHECK_EQ(agx_uat_unmap(&u, 0 - AGX_UAT_PAGE, 2 * AGX_UAT_PAGE), AGX_EINVAL);
    CHECK_EQ(agx_uat_unmap(&u, VA(0, 0, 1), 0 - AGX_UAT_PAGE), AGX_EINVAL);
    CHECK_EQ(u.root[0][0], 0); /* no table was allocated by a refused map */
}

/* The glue is not built on the host, so this checks its text. Since plan T13 the ladder is core/agx_bringup.c: agx_wddm.c hands both
 * agx_os_wdm functions to agx_bringup (b->map_phys / b->unmap_phys) before agx_bringup_run, and agx_bringup.c installs them into the
 * UAT after agx_uat_init and before agx_uat_program. agx_os_wdm.h declares them with the signatures of agx_uat.map_phys/unmap_phys.
 * The compile of wddm/ against the WDK headers (tests/agxkmd_host/check_wdk_syntax.sh) proves the types. */
static char *slurp(const char *path)
{
    FILE *fp = fopen(path, "rb");
    char *buf;
    long n;

    if (!fp)
        return NULL;
    fseek(fp, 0, SEEK_END);
    n = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    buf = malloc((size_t)n + 1);
    if (buf && fread(buf, 1, (size_t)n, fp) == (size_t)n)
        buf[n] = 0;
    else {
        free(buf);
        buf = NULL;
    }
    fclose(fp);
    return buf;
}

/* The text of one function: from its signature to the first line that is a lone closing brace (malloc'ed, NULL when absent). */
static char *fn_body(const char *src, const char *sig)
{
    const char *b = strstr(src, sig);
    const char *e = b ? strstr(b, "\n}\n") : NULL;
    char *out;

    if (!e)
        return NULL;
    out = malloc((size_t)(e - b) + 4);
    memcpy(out, b, (size_t)(e - b) + 3);
    out[(e - b) + 3] = 0;
    return out;
}

TEST(the_wddm_glue_sets_both_attach_hooks_between_uat_init_and_uat_program) {
    char *src = slurp("../../win/gpu/agxkmd/wddm/agx_os_wdm.c");
    char *hdr = slurp("../../win/gpu/agxkmd/wddm/agx_os_wdm.h");
    char *core = slurp("../../win/gpu/agxkmd/core/agx_bringup.c");
    char *gpu = slurp("../../win/gpu/agxkmd/core/agx_gpu.c");
    char *light = slurp("../../win/gpu/agxkmd/core/agx_gpu_light.c");
    char *setup, *bring, *start;
    const char *init, *map, *unmap, *prog;

    CHECK(src != NULL);
    CHECK(hdr != NULL);
    CHECK(core != NULL);
    CHECK(gpu != NULL);
    CHECK(light != NULL);
    if (!src || !hdr || !core || !gpu || !light) {
        free(light);
        free(src);
        free(hdr);
        free(core);
        free(gpu);
        return;
    }
    /* S13a: the WDM agx_os carries both hooks; the shared start hands them to the ladder in agx_gpu_setup, and agx_gpu_light_start (the one start both glues call, with
     * the WDM agx_os) runs agx_gpu_setup before agx_gpu_bringup, which is where agx_bringup_run runs. Each ordering is inside one function, so it is a real call order,
     * not the position of two functions in a file (F9 of the review). */
    CHECK(strstr(src, "w->os.map_phys = agx_os_wdm_map_phys;") != NULL);
    CHECK(strstr(src, "w->os.unmap_phys = agx_os_wdm_unmap_phys;") != NULL);
    setup = fn_body(gpu, "int agx_gpu_setup(");
    bring = fn_body(gpu, "agx_status agx_gpu_bringup(");
    start = fn_body(light, "agx_status agx_gpu_light_start(");
    CHECK(setup && bring && start);
    CHECK(setup && strstr(setup, "b->map_phys = os->map_phys;") && strstr(setup, "b->unmap_phys = os->unmap_phys;") && strstr(setup, "b->uat = &g->uat;"));
    CHECK(bring && strstr(bring, "agx_bringup_run(&g->bu)") != NULL);
    CHECK(setup && strstr(setup, "agx_bringup_run(") == NULL);
    {
        const char *ps = start ? strstr(start, "agx_gpu_setup(g, os, &in, c->winram_top)") : NULL;
        const char *pb = start ? strstr(start, "agx_gpu_bringup(g)") : NULL;

        CHECK(ps && pb && ps < pb);
    }
    free(setup);
    free(bring);
    free(start);
    /* core: installed into the UAT between agx_uat_init and agx_uat_program */
    init = strstr(core, "agx_uat_init(b->uat, dev->os)");
    map = strstr(core, "b->uat->map_phys = b->map_phys;");
    unmap = strstr(core, "b->uat->unmap_phys = b->unmap_phys;");
    prog = strstr(core, "agx_uat_program(dev)");
    CHECK(init && map && unmap && prog);
    CHECK(init < map && map < prog && init < unmap && unmap < prog);
    CHECK(strstr(hdr, "void *agx_os_wdm_map_phys(agx_os *os, uint64_t pa, size_t bytes);") != NULL);
    CHECK(strstr(hdr, "void agx_os_wdm_unmap_phys(agx_os *os, void *va, size_t bytes);") != NULL);
    free(src);
    free(hdr);
    free(core);
    free(gpu);
    free(light);
}

/* ---- AU3-2: secure-unmap MemDesc ring (VR3 Q2) ---- */
static uint32_t md_rd32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static void md_wr32(uint8_t *p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (8 * i)); }

TEST(memdesc_entry_unmap_band_va_matches_kext_layout) {
    static const uint8_t want[AGX_MEMDESC_ENT_BYTES] = {
        0x00, 0x40, 0x00, 0xc0, 0x20, 0xfc, 0xff, 0xff, 0, 0, 0, 0, 0x40, 0, 0, 0, 0x01, 0, 0x02, 0, 0, 0, 0, 0};
    uint8_t e[AGX_MEMDESC_ENT_BYTES];

    memset(e, 0xa5, sizeof e);
    agx_memdesc_entry_unmap(0xfffffc20c0004000ull, 0x40, 14, 0, e);
    CHECK_MEM(e, want, sizeof e);
}

TEST(memdesc_entry_flags_zero_outside_band_or_with_2b1_bit0) {
    uint8_t e[AGX_MEMDESC_ENT_BYTES];

    agx_memdesc_entry_unmap(0xfffffc20c0004000ull, 0, 14, 1, e);
    CHECK_EQ(e[0x12] | e[0x13], 0);
    agx_memdesc_entry_unmap(0xfffffc20bfffffffull, 0, 14, 0, e); /* exclusive low bound */
    CHECK_EQ(e[0x12], 0);
    agx_memdesc_entry_unmap(0xfffffc2180000000ull, 0, 14, 0, e); /* exclusive high bound */
    CHECK_EQ(e[0x12], 0);
    agx_memdesc_entry_unmap(0xfffffc20c0000000ull, 0, 14, 0, e);
    CHECK_EQ(e[0x12], 2);
    agx_memdesc_entry_unmap(0x1000, 0, 14, 0, e);
    CHECK_EQ(e[0x12], 0);
    CHECK_EQ(e[0x0c], 0); /* ctx as given */
    agx_memdesc_entry_unmap(0x1000, 0x40, 16, 0, e);
    CHECK_EQ(e[0x10], 4); /* 1 << (16 - 14) */
}

TEST(memdesc_entry_unmap_page_shift_field_edges) {
    uint8_t e[AGX_MEMDESC_ENT_BYTES];

    /* +0x10 u16 = 1 << (page_shift - 14) for 14..29 (the MSVC C4334 line); outside that range the field stays 0 */
    agx_memdesc_entry_unmap(0x1000, 0, 14, 0, e);
    CHECK_EQ(e[0x10] | e[0x11] << 8, 0x0001);
    agx_memdesc_entry_unmap(0x1000, 0, 15, 0, e);
    CHECK_EQ(e[0x10] | e[0x11] << 8, 0x0002);
    agx_memdesc_entry_unmap(0x1000, 0, 21, 0, e);
    CHECK_EQ(e[0x10] | e[0x11] << 8, 0x0080);
    agx_memdesc_entry_unmap(0x1000, 0, 28, 0, e);
    CHECK_EQ(e[0x10] | e[0x11] << 8, 0x4000);
    agx_memdesc_entry_unmap(0x1000, 0, 29, 0, e);
    CHECK_EQ(e[0x10] | e[0x11] << 8, 0x8000);
    agx_memdesc_entry_unmap(0x1000, 0, 13, 0, e);
    CHECK_EQ(e[0x10] | e[0x11], 0);
    agx_memdesc_entry_unmap(0x1000, 0, 30, 0, e);
    CHECK_EQ(e[0x10] | e[0x11], 0);
}

TEST(memdesc_handshake_only_in_band_with_map58_bit3_clear) {
    CHECK(agx_memdesc_handshake_applies(0xfffffc20c0004000ull, 0x00));
    CHECK(agx_memdesc_handshake_applies(0xfffffc20c0004000ull, 0xf7));
    CHECK(!agx_memdesc_handshake_applies(0xfffffc20c0004000ull, 0x08));
    CHECK(!agx_memdesc_handshake_applies(0x1000, 0));
    CHECK(!agx_memdesc_handshake_applies(AGX_MEMDESC_BAND_LO, 0));
    CHECK(!agx_memdesc_handshake_applies(AGX_MEMDESC_BAND_HI, 0));
}

TEST(memdesc_push_kicks_at_three_quarters) {
    static uint8_t ring[AGX_MEMDESC_BYTES];
    uint8_t e[AGX_MEMDESC_ENT_BYTES];
    bool kick = true;

    memset(e, 0x11, sizeof e);
    memset(ring, 0, sizeof ring);
    md_wr32(ring + AGX_MEMDESC_HDR_WRITE, 191);
    CHECK_EQ(agx_memdesc_push(ring, e, &kick), AGX_OK);
    CHECK(!kick);
    CHECK_EQ(md_rd32(ring + AGX_MEMDESC_HDR_WRITE), 192);
    CHECK_MEM(ring + AGX_MEMDESC_ENT_OFF + 191 * AGX_MEMDESC_ENT_BYTES, e, sizeof e);
    CHECK_EQ(agx_memdesc_push(ring, e, &kick), AGX_OK);
    CHECK(kick);
    CHECK_EQ(md_rd32(ring + AGX_MEMDESC_HDR_WRITE), 193);
}

TEST(memdesc_push_full_is_ebusy_and_writes_nothing) {
    static uint8_t ring[AGX_MEMDESC_BYTES], snap[AGX_MEMDESC_BYTES];
    uint8_t e[AGX_MEMDESC_ENT_BYTES];
    bool kick = false;

    memset(e, 0x22, sizeof e);
    memset(ring, 0, sizeof ring);
    md_wr32(ring + AGX_MEMDESC_HDR_READ, 5);
    md_wr32(ring + AGX_MEMDESC_HDR_WRITE, 4);
    memcpy(snap, ring, sizeof ring);
    /* Ruling: the tree has no AGX_EBUSY; EAGAIN is its busy status. The kext would already have kicked here (0xba0e7c-0xea8 precedes the spin); push reports no kick */
    CHECK_EQ(agx_memdesc_push(ring, e, &kick), AGX_EAGAIN);
    CHECK_MEM(ring, snap, sizeof ring);
    CHECK(!kick);
}

TEST(memdesc_push_full_at_the_wrap) {
    static uint8_t ring[AGX_MEMDESC_BYTES], snap[AGX_MEMDESC_BYTES];
    uint8_t e[AGX_MEMDESC_ENT_BYTES];
    bool kick = false;

    memset(e, 0x44, sizeof e);
    memset(ring, 0, sizeof ring);
    md_wr32(ring + AGX_MEMDESC_HDR_READ, 0);
    md_wr32(ring + AGX_MEMDESC_HDR_WRITE, 255); /* (255 + 1) & 0xff == 0 == read */
    memcpy(snap, ring, sizeof ring);
    CHECK_EQ(agx_memdesc_push(ring, e, &kick), AGX_EAGAIN);
    CHECK_MEM(ring, snap, sizeof ring);
    CHECK_EQ(md_rd32(ring + AGX_MEMDESC_HDR_WRITE), 255);
}

TEST(memdesc_push_wraps_write_at_256) {
    static uint8_t ring[AGX_MEMDESC_BYTES];
    uint8_t e[AGX_MEMDESC_ENT_BYTES];
    bool kick;

    memset(e, 0x33, sizeof e);
    memset(ring, 0, sizeof ring);
    md_wr32(ring + AGX_MEMDESC_HDR_READ, 100);
    md_wr32(ring + AGX_MEMDESC_HDR_WRITE, 255);
    CHECK_EQ(agx_memdesc_push(ring, e, &kick), AGX_OK);
    CHECK_EQ(md_rd32(ring + AGX_MEMDESC_HDR_WRITE), 0);
    CHECK_MEM(ring + AGX_MEMDESC_ENT_OFF + 255 * AGX_MEMDESC_ENT_BYTES, e, sizeof e);
}

TEST(memdesc_push_rejects_index_0x100) {
    static uint8_t ring[AGX_MEMDESC_BYTES], snap[AGX_MEMDESC_BYTES];
    uint8_t e[AGX_MEMDESC_ENT_BYTES] = {0};
    bool kick;

    memset(ring, 0, sizeof ring);
    md_wr32(ring + AGX_MEMDESC_HDR_WRITE, 0x100);
    memcpy(snap, ring, sizeof ring);
    CHECK_EQ(agx_memdesc_push(ring, e, &kick), AGX_EINVAL);
    CHECK_MEM(ring, snap, sizeof ring);
    md_wr32(ring + AGX_MEMDESC_HDR_WRITE, 0);
    md_wr32(ring + AGX_MEMDESC_HDR_READ, 0x100);
    CHECK_EQ(agx_memdesc_push(ring, e, &kick), AGX_EINVAL);
    CHECK_EQ(agx_memdesc_push(NULL, e, &kick), AGX_EINVAL);
    CHECK_EQ(agx_memdesc_push(ring, NULL, &kick), AGX_EINVAL);
    CHECK_EQ(agx_memdesc_push(ring, e, NULL), AGX_EINVAL);
}

TEST(memdesc_empty) {
    static uint8_t ring[AGX_MEMDESC_BYTES];

    memset(ring, 0, sizeof ring);
    CHECK(agx_memdesc_empty(ring));
    md_wr32(ring + AGX_MEMDESC_HDR_WRITE, 1);
    CHECK(!agx_memdesc_empty(ring));
    md_wr32(ring + AGX_MEMDESC_HDR_READ, 1);
    CHECK(agx_memdesc_empty(ring));
}

/* ---- Plan AU4-1: the firmware CPU's slot-2 VA rule (U-13b, VR4 Q1, design round-4 A.1) ---- */

TEST(fwcpu_slot2_bounds) {
    CHECK(agx_fwcpu_va_ok(AGX_FWCPU_SLOT2_BASE, 0x4000));
    CHECK(agx_fwcpu_va_ok(AGX_FWCPU_SLOT2_END - 0x4000, 0x4000));
    CHECK(agx_fwcpu_va_ok(AGX_FWCPU_SLOT2_BASE, AGX_FWCPU_SLOT2_END - AGX_FWCPU_SLOT2_BASE)); /* the whole slot */
    CHECK(!agx_fwcpu_va_ok(AGX_FWCPU_SLOT2_END, 0x4000));
    CHECK(!agx_fwcpu_va_ok(AGX_FWCPU_SLOT2_END - 0x3fff, 0x4000));               /* one byte over the end */
    CHECK(!agx_fwcpu_va_ok(AGX_FWCPU_SLOT2_BASE - 1, 0x4000));
    CHECK(!agx_fwcpu_va_ok(AGX_FWCPU_SLOT2_BASE - 1, 1));
    CHECK(!agx_fwcpu_va_ok(0xf00000000ULL, 0x4000));                              /* a bank-0 VA (TTBR0, EPD0 = 1) */
    CHECK(!agx_fwcpu_va_ok(0xfffffc1000000000ULL, 0x4000));                       /* root entry 1, the private window */
    CHECK(!agx_fwcpu_va_ok(0xfffffc3000000000ULL, 0x4000));                       /* root entry 3: no writer found, refused */
    CHECK(!agx_fwcpu_va_ok(AGX_FWCPU_SLOT2_BASE, 0));                             /* len 0 */
    CHECK(!agx_fwcpu_va_ok(AGX_FWCPU_SLOT2_BASE + 0x1000, UINT64_MAX));           /* va + len wraps */
    CHECK(!agx_fwcpu_va_ok(0xffffffffffffc000ULL, 0x8000));                       /* wraps past 2^64 */
}

TEST(fwcpu_init_va_rebuilds_slot2_va) {
    CHECK_EQ(agx_fwcpu_init_va(0x0081000000000000ULL | (0xfffffc2000004000ULL & 0xfffffffffffULL)), 0xfffffc2000004000ULL);
    /* only the low 44 bits of the word take part, the flag bits do not */
    CHECK_EQ(agx_fwcpu_init_va(0xffffffffffffffffULL), 0xffffffffffffffffULL);
    CHECK_EQ(agx_fwcpu_init_va(0), 0xfffff00000000000ULL);
}

TEST(fwcpu_init_va_of_bank0_block_is_not_the_block) {
    uint64_t va = agx_fwcpu_init_va(0xf00000000ULL); /* what the firmware dereferences for a bank-0 init block */

    CHECK_EQ(va, 0xfffff00f00000000ULL);
    CHECK(va != 0xf00000000ULL);
    CHECK(!agx_fwcpu_va_ok(va, 0x4000)); /* and it is outside slot 2 */
}

TEST(fwcpu_reply_va_sign_extends_bit43) {
    CHECK_EQ(agx_fwcpu_reply_va(0xc20c0004000ULL), 0xfffffc20c0004000ULL);
    CHECK_EQ(agx_fwcpu_reply_va(0xe00000000ULL), 0xe00000000ULL);
    CHECK_EQ(agx_fwcpu_reply_va(0x80000000000ULL), 0xfffff80000000000ULL); /* bit 43 alone */
    CHECK_EQ(agx_fwcpu_reply_va(0x7ffffffffffULL), 0x7ffffffffffULL);      /* bit 42 alone stays positive */
    CHECK_EQ(agx_fwcpu_reply_va(0xfffffc2000004000ULL), 0xfffffc2000004000ULL); /* bits above 43 are dropped, bit 43 extends again */
}

/* ---- Plan AU4-2: shared-L2 helpers as pure code (U-13c, VR4 Q1.5 and Q2, design round-4 A.2) ---- */

TEST(shl2_index_of_kext_ranges) {
    unsigned idx = 0xdead;

    CHECK_EQ(agx_uat_shl2_index(0xfffffc2000004000ULL, &idx), AGX_OK);
    CHECK_EQ(idx, 0u);
    CHECK_EQ(agx_uat_shl2_index(0xfffffc20c0000000ULL, &idx), AGX_OK);
    CHECK_EQ(idx, 0x60u);
    CHECK_EQ(agx_uat_shl2_index(0xfffffc2180000000ULL, &idx), AGX_OK);
    CHECK_EQ(idx, 0xc0u);
    CHECK_EQ(agx_uat_shl2_index(0xfffffc2181400000ULL, &idx), AGX_OK); /* same 32 MiB entry as the region-17 base */
    CHECK_EQ(idx, 0xc0u);
    CHECK_EQ(agx_uat_shl2_index(0xfffffc2fffffc000ULL, &idx), AGX_OK);
    CHECK_EQ(idx, 0x7ffu);
    idx = 0xdead;
    CHECK_EQ(agx_uat_shl2_index(0xf00000000ULL, &idx), AGX_EINVAL);
    CHECK_EQ(idx, 0xdeadu); /* untouched on refusal */
    CHECK_EQ(agx_uat_shl2_index(0xfffffc3000000000ULL, &idx), AGX_EINVAL);
    CHECK_EQ(agx_uat_shl2_index(0xfffffc2000004000ULL, NULL), AGX_EINVAL);
}

TEST(shl2_table_desc_masks_and_refuses) {
    CHECK_EQ(agx_uat_shl2_table_desc(0x812344000ULL), 0x812344003ULL);
    CHECK_EQ(agx_uat_shl2_table_desc(0x812345000ULL), 0); /* 4 KiB aligned only */
    CHECK_EQ(agx_uat_shl2_table_desc(0x812344008ULL), 0);
    CHECK_EQ(agx_uat_shl2_table_desc(1ULL << 41), 0);
    CHECK_EQ(agx_uat_shl2_table_desc(0), 0); /* driver fail-closed policy */
    CHECK_EQ(agx_uat_shl2_table_desc((1ULL << 41) - 0x4000), ((1ULL << 41) - 0x4000) | 3); /* top of the 0x1fffffff000 mask */
}

TEST(root2_desc_forms_m5) {
    CHECK_EQ(agx_uat_root2_desc_sptm(0x10bfff24000ULL), 0x10bfff24003ULL);
    CHECK_EQ(agx_uat_root2_desc_fwcpu(0x10bfff24000ULL), 0x0020010bfff244cbULL); /* bit 53 set | 0x4cb */
    CHECK_EQ(agx_uat_root2_desc_sptm(0x10bfff24004ULL), 0);
    CHECK_EQ(agx_uat_root2_desc_fwcpu(0x10bfff24004ULL), 0);
    CHECK_EQ(agx_uat_root2_desc_sptm(1ULL << 47), 0);
    CHECK_EQ(agx_uat_root2_desc_fwcpu(1ULL << 47), 0);
    CHECK_EQ(agx_uat_root2_desc_sptm(0), 0);  /* driver policy */
    CHECK_EQ(agx_uat_root2_desc_fwcpu(0), 0); /* PROVEN: no entry 2 for S2xG == 0 */
}

TEST(fwcpu_root_expect_m5) {
    uint64_t q[3] = {1, 2, 3};

    agx_fwcpu_root_expect(0x10bfff28000ULL, 0x10bfff24000ULL, q);
    CHECK_EQ(q[0], 0x10bfff2c403ULL);
    CHECK_EQ(q[1], 0); /* no writer of root entry 1 found, UNRESOLVED, expected zero */
    CHECK_EQ(q[2], 0x0020010bfff244cbULL);
    agx_fwcpu_root_expect(0x10bfff28000ULL, 0, q);
    CHECK_EQ(q[0], 0x10bfff2c403ULL);
    CHECK_EQ(q[1], 0);
    CHECK_EQ(q[2], 0);
}

TEST(shl2_link_fills_zero_entry_only) {
    static uint64_t page[AGX_UAT_SHL2_ENTRIES];
    uint64_t before[AGX_UAT_SHL2_ENTRIES];
    bool inst = false;

    CHECK_EQ(agx_uat_shl2_link(page, 0xfffffc20c0004000ULL, 0x812344000ULL, &inst), AGX_OK);
    CHECK(inst);
    CHECK_EQ(page[0x60], 0x812344003ULL);
    for (unsigned i = 0; i < AGX_UAT_SHL2_ENTRIES; i++)
        if (i != 0x60)
            CHECK_EQ(page[i], 0); /* only the entry of va is written */
    memcpy(before, page, sizeof before);
    /* a second VA in the same 32 MiB entry with a different table is a foreign entry now */
    inst = true;
    CHECK_EQ(agx_uat_shl2_link(page, 0xfffffc20c0008000ULL, 0x812348000ULL, &inst), AGX_EUNRESOLVED);
    CHECK(!inst);
    CHECK(memcmp(before, page, sizeof before) == 0);
}

TEST(shl2_link_same_desc_is_noop) {
    static uint64_t page[AGX_UAT_SHL2_ENTRIES];
    bool inst = true;

    page[0xc0] = 0x812344003ULL;
    CHECK_EQ(agx_uat_shl2_link(page, 0xfffffc2181400000ULL, 0x812344000ULL, &inst), AGX_OK);
    CHECK(!inst);
    CHECK_EQ(page[0xc0], 0x812344003ULL);
}

TEST(shl2_link_refuses_foreign_entry_writes_nothing) {
    static uint64_t page[AGX_UAT_SHL2_ENTRIES];
    uint64_t before[AGX_UAT_SHL2_ENTRIES];
    bool inst = true;

    for (unsigned i = 0; i < AGX_UAT_SHL2_ENTRIES; i += 7)
        page[i] = 0x5000000000ULL + ((uint64_t)i << 14) + 3; /* a populated page, not just zeros */
    page[0x60] = 0xdead0003ULL;
    memcpy(before, page, sizeof before);
    CHECK_EQ(agx_uat_shl2_link(page, 0xfffffc20c0004000ULL, 0x812344000ULL, &inst), AGX_EUNRESOLVED);
    CHECK(!inst);
    CHECK(memcmp(before, page, sizeof before) == 0);
}

TEST(shl2_link_rejects_bank0_and_null) {
    static uint64_t page[AGX_UAT_SHL2_ENTRIES];
    uint64_t zero[AGX_UAT_SHL2_ENTRIES] = {0};
    bool inst = true;

    CHECK_EQ(agx_uat_shl2_link(page, 0xf00000000ULL, 0x812344000ULL, &inst), AGX_EINVAL);   /* bank-0 VA */
    CHECK(!inst);
    /* AU4-2 review L-2: every refusal that has an installed pointer must clear it; re-arm before each call */
    inst = true;
    CHECK_EQ(agx_uat_shl2_link(page, 0xfffffc3000000000ULL, 0x812344000ULL, &inst), AGX_EINVAL); /* root entry 3 */
    CHECK(!inst);
    inst = true;
    CHECK_EQ(agx_uat_shl2_link(page, 0xfffffc20c0004000ULL, 0x812345000ULL, &inst), AGX_EINVAL); /* l3 not 16 KiB aligned */
    CHECK(!inst);
    inst = true;
    CHECK_EQ(agx_uat_shl2_link(page, 0xfffffc20c0004000ULL, 1ULL << 41, &inst), AGX_EINVAL);     /* l3 out of range */
    CHECK(!inst);
    inst = true;
    CHECK_EQ(agx_uat_shl2_link(NULL, 0xfffffc20c0004000ULL, 0x812344000ULL, &inst), AGX_EINVAL);
    CHECK(!inst);
    CHECK_EQ(agx_uat_shl2_link(page, 0xfffffc20c0004000ULL, 0x812344000ULL, NULL), AGX_EINVAL);
    inst = true;
    CHECK_EQ(agx_uat_shl2_link(page, 0xfffffc20c0004000ULL, 0, &inst), AGX_EINVAL); /* l3 PA 0 */
    CHECK(!inst);
    CHECK(memcmp(zero, page, sizeof zero) == 0); /* nothing written by any refusal */
}

/* ---- Plan AU4-4 (U-13b, U-13c): agx_uat_map into the firmware CPU's slot 2 through the shared L2 ---- */

static uint64_t s2page[AGX_UAT_SHL2_ENTRIES] __attribute__((aligned(0x4000))); /* a fake shared-L2 page (CPU view) */
#define SHL2_PA 0x10bfff24000ULL /* M5 ADT gfx-shared-l2-region-base [PROVEN ioreg 12271]; a label here */
#define S2 0xfffffc2000000000ULL /* AGX_FWCPU_SLOT2_BASE, gart record 8 */
#define S2_FW9 0xfffffc20c0000000ULL
#define PA_RO 0x812344000ULL

static void setup_slot2(void)
{
    setup();
    f.low_pa = 2; /* L3 PAs below 2^41, linkable (agx_uat_shl2_table_desc) */
    memset(s2page, 0, sizeof s2page);
    u.shl2 = s2page;
    u.shl2_pa = SHL2_PA;
}

static bool s2page_zero_except(unsigned a, unsigned b)
{
    for (unsigned i = 0; i < AGX_UAT_SHL2_ENTRIES; i++)
        if (i != a && i != b && s2page[i])
            return false;
    return true;
}

TEST(slot2_map_needs_shl2_view) {
    unsigned live;

    setup();
    f.low_pa = 2;
    memset(s2page, 0, sizeof s2page);
    live = f.live_allocs;
    CHECK_EQ(agx_uat_map(&u, S2 + AGX_UAT_PAGE, PA_RO, AGX_UAT_PAGE, AGX_UAT_CLASS_FWBUF_RO), AGX_EUNRESOLVED); /* no view at all */
    u.shl2 = s2page;
    CHECK_EQ(agx_uat_map(&u, S2 + AGX_UAT_PAGE, PA_RO, AGX_UAT_PAGE, AGX_UAT_CLASS_FWBUF_RO), AGX_EUNRESOLVED); /* view but no PA */
    u.shl2 = NULL;
    u.shl2_pa = SHL2_PA;
    CHECK_EQ(agx_uat_map(&u, S2 + AGX_UAT_PAGE, PA_RO, AGX_UAT_PAGE, AGX_UAT_CLASS_FWBUF_RO), AGX_EUNRESOLVED); /* PA but no view */
    CHECK(strstr(f.last_log, "shared L2") != NULL);
    CHECK_EQ(f.live_allocs, live); /* nothing allocated: no mirror, no L3 page */
    CHECK(u.shl2_l3 == NULL);
    CHECK(s2page_zero_except(AGX_UAT_SHL2_ENTRIES, AGX_UAT_SHL2_ENTRIES));
    CHECK(!fake_uat_walk(&u, 0, S2 + AGX_UAT_PAGE, NULL, NULL));
}

TEST(slot2_map_links_l3_into_zero_shl2_entry_and_writes_pte_live_leaf) {
    uint64_t pa = 0, leaf = 0, want, d0;

    setup_slot2();
    CHECK_EQ(agx_uat_map(&u, S2 + AGX_UAT_PAGE, PA_RO, AGX_UAT_PAGE, AGX_UAT_CLASS_FWBUF_RO), AGX_OK);
    /* shared-L2 entry 0 = MAP_TABLE descriptor of the driver's L3 page (sptm b9f68:60 [PROVEN]); no other entry written */
    CHECK(u.shl2_l3 != NULL && u.shl2_l3[0] != NULL);
    d0 = s2page[0];
    CHECK(d0 != 0);
    CHECK_EQ(d0, agx_uat_shl2_table_desc(u.shl2_l3_pa[0]));
    CHECK(s2page_zero_except(0, AGX_UAT_SHL2_ENTRIES));
    /* the leaf is the SPTM live leaf of flags 0x9 in bank 1 (plan value) */
    CHECK(fake_uat_walk(&u, 0, S2 + AGX_UAT_PAGE, &pa, &leaf));
    CHECK_EQ(pa, PA_RO);
    CHECK_EQ(leaf, 0x008000081234444bULL);
    /* the driver's own bank-1 root entry 2 is not written and no ctx-0 table exists for it (HWQ-A25 addendum 1) */
    CHECK_EQ(u.root[1][2], 0);
    CHECK(u.pde[1][2] == NULL);
    CHECK(!fake_uat_walk(&u, 0, (S2 + AGX_UAT_PAGE) & ((1ULL << 43) - 1), NULL, NULL));
    /* a second page under the same entry: the entry is not touched again */
    CHECK_EQ(agx_uat_map(&u, S2 + 2 * AGX_UAT_PAGE, PA_RO + AGX_UAT_PAGE, AGX_UAT_PAGE, AGX_UAT_CLASS_FWBUF_RW), AGX_OK);
    CHECK_EQ(s2page[0], d0);
    CHECK(fake_uat_walk(&u, 0, S2 + 2 * AGX_UAT_PAGE, &pa, &leaf));
    CHECK_EQ(agx_uat_pte_live(PA_RO + AGX_UAT_PAGE, 0xb, true, &want), AGX_OK);
    CHECK_EQ(leaf, want);
    CHECK_EQ(leaf & ~AGX_UAT_PA_MASK, 0x00c000000000044bULL);
    /* range 9 (T1/E4, shared 0x3) at L2 index 0x60, range 10 (region 17, 0x7) at 0xc0 */
    CHECK_EQ(agx_uat_map(&u, S2_FW9, PA_RO + 2 * AGX_UAT_PAGE, AGX_UAT_PAGE, AGX_UAT_CLASS_SHARED_RW), AGX_OK);
    CHECK(fake_uat_walk(&u, 0, S2_FW9, &pa, &leaf));
    CHECK_EQ(leaf, (PA_RO + 2 * AGX_UAT_PAGE) | 0x00c0000000000443ULL);
    CHECK_EQ(agx_uat_map(&u, 0xfffffc2180000000ULL, 0x2300000000ULL, AGX_UAT_PAGE, AGX_UAT_CLASS_FW_MMIO), AGX_OK);
    CHECK(fake_uat_walk(&u, 0, 0xfffffc2180000000ULL, &pa, &leaf));
    CHECK_EQ(leaf, 0x2300000000ULL | 0x00c0000000000447ULL);
    CHECK(s2page[0x60] != 0 && s2page[0xc0] != 0);
    /* a range across a 32 MiB L2 boundary links the next entry too */
    CHECK_EQ(agx_uat_map(&u, S2 + 0x2000000 - AGX_UAT_PAGE, PA_RO, 2 * AGX_UAT_PAGE, AGX_UAT_CLASS_FWBUF_RO), AGX_OK);
    CHECK(s2page[1] != 0 && s2page[1] == agx_uat_shl2_table_desc(u.shl2_l3_pa[1]));
    CHECK(fake_uat_walk(&u, 0, S2 + 0x2000000, &pa, NULL));
    CHECK_EQ(pa, PA_RO + AGX_UAT_PAGE);
    CHECK_EQ(u.root[1][2], 0);
}

TEST(slot2_map_refuses_foreign_shl2_entry_whole_range_untouched) {
    uint64_t before[AGX_UAT_SHL2_ENTRIES];
    unsigned live;

    setup_slot2();
    s2page[0x61] = 0xdead0003ULL; /* an Apple-owned (or unknown) entry inside the second 32 MiB of range 9 */
    memcpy(before, s2page, sizeof before);
    live = f.live_allocs;
    /* 64 MiB from the range-9 base covers entries 0x60 (zero) and 0x61 (foreign): nothing of the range is written */
    CHECK_EQ(agx_uat_map(&u, S2_FW9, PA_RO, 0x4000000, AGX_UAT_CLASS_SHARED_RW), AGX_EUNRESOLVED);
    CHECK(memcmp(before, s2page, sizeof before) == 0);
    CHECK_EQ(f.live_allocs, live);
    CHECK(!fake_uat_walk(&u, 0, S2_FW9, NULL, NULL));
    /* an entry the driver linked that someone changed afterwards is not the driver's any more either */
    CHECK_EQ(agx_uat_map(&u, S2 + AGX_UAT_PAGE, PA_RO, AGX_UAT_PAGE, AGX_UAT_CLASS_FWBUF_RO), AGX_OK);
    s2page[0] += AGX_UAT_PAGE;
    memcpy(before, s2page, sizeof before);
    CHECK_EQ(agx_uat_map(&u, S2 + 2 * AGX_UAT_PAGE, PA_RO, AGX_UAT_PAGE, AGX_UAT_CLASS_FWBUF_RO), AGX_EUNRESOLVED);
    CHECK(memcmp(before, s2page, sizeof before) == 0);
    CHECK_EQ(u.shl2_l3[0][2], 0); /* no leaf behind the changed entry either */
}

/* AU4-4 fix 1 (review M-1): the allocation hook is a window between the step-1 entry check and the step-4 link; a writer that sets a shared-L2
 * entry there must make the call fail with AGX_EUNRESOLVED, never leave an unlinked mapping that reports success */
static void *(*race_real_alloc)(agx_os *, size_t, size_t, uint64_t *);
static int race_allocs_left, race_entry;
static uint64_t race_value;

static void *race_alloc(agx_os *os, size_t bytes, size_t align, uint64_t *out_pa)
{
    void *p = race_real_alloc(os, bytes, align, out_pa);

    if (race_allocs_left > 0 && --race_allocs_left == 0)
        s2page[race_entry] = race_value == 1 ? agx_uat_shl2_table_desc(*out_pa) : race_value; /* the firmware CPU (or anything sharing the page) writes the entry now */
    return p;
}

static void race_arm(int after_allocs, int entry, uint64_t value)
{
    race_real_alloc = f.os.alloc_coherent;
    race_allocs_left = after_allocs;
    race_entry = entry;
    race_value = value;
    f.os.alloc_coherent = race_alloc;
}

TEST(slot2_map_foreign_entry_written_during_l3_alloc_is_refused_and_cleaned) {
    unsigned live;

    setup_slot2();
    live = f.live_allocs;
    race_arm(3, 0, 0xdead4003ULL); /* allocs: the two mirrors, then the L3 page of entry 0 */
    CHECK_EQ(agx_uat_map(&u, S2 + AGX_UAT_PAGE, PA_RO, AGX_UAT_PAGE, AGX_UAT_CLASS_FWBUF_RO), AGX_EUNRESOLVED);
    f.os.alloc_coherent = race_real_alloc;
    CHECK_EQ(s2page[0], 0xdead4003ULL); /* the foreign value is unchanged */
    CHECK(!fake_uat_walk(&u, 0, S2 + AGX_UAT_PAGE, NULL, NULL)); /* no reachable leaf */
    CHECK(u.shl2_l3 != NULL && u.shl2_l3[0] == NULL);
    CHECK_EQ(u.shl2_l3_pa[0], 0);
    CHECK_EQ(f.live_allocs, live + 2); /* the two mirror pages only */
    CHECK_EQ(f.keep_calls, 0); /* A9-L1: the store never happened, the page was freed, not kept */
    CHECK(s2page_zero_except(0, AGX_UAT_SHL2_ENTRIES));
}

TEST(slot2_map_foreign_entry_above_i0_keeps_earlier_links_and_frees_the_rest) {
    unsigned live;

    setup_slot2();
    live = f.live_allocs;
    /* entries 0, 1, 2 (96 MiB from the slot base): allocs are mirror, mirror, L3[0], L3[1], L3[2]; the writer hits entry 1 after L3[1] */
    race_arm(4, 1, 0xdead8003ULL);
    CHECK_EQ(agx_uat_map(&u, S2, PA_RO, 3 * 0x2000000ULL, AGX_UAT_CLASS_FWBUF_RO), AGX_EUNRESOLVED);
    f.os.alloc_coherent = race_real_alloc;
    CHECK_EQ(s2page[1], 0xdead8003ULL);
    CHECK_EQ(s2page[0], agx_uat_shl2_table_desc(u.shl2_l3_pa[0])); /* linked before the foreign entry: stays the driver's own, empty */
    CHECK(u.shl2_l3[0] != NULL && u.shl2_l3[1] == NULL && u.shl2_l3[2] == NULL);
    CHECK_EQ(s2page[2], 0); /* nothing linked past it */
    CHECK_EQ(f.live_allocs, live + 3); /* two mirrors and L3[0] */
    CHECK(!fake_uat_walk(&u, 0, S2, NULL, NULL));
    CHECK(!fake_uat_walk(&u, 0, S2 + 0x2000000ULL, NULL, NULL));
}

TEST(slot2_map_foreign_entry_never_frees_a_page_of_an_earlier_call) {
    unsigned live;
    uint64_t *l3;
    uint64_t d0;

    setup_slot2();
    CHECK_EQ(agx_uat_map(&u, S2 + AGX_UAT_PAGE, PA_RO, AGX_UAT_PAGE, AGX_UAT_CLASS_FWBUF_RO), AGX_OK);
    l3 = u.shl2_l3[0];
    d0 = s2page[0];
    live = f.live_allocs;
    /* the entry of the earlier page turns foreign while the new L3 page of entry 1 is allocated */
    race_arm(1, 0, 0xdead4003ULL);
    CHECK_EQ(agx_uat_map(&u, S2 + 0x2000000ULL - AGX_UAT_PAGE, PA_RO, 2 * AGX_UAT_PAGE, AGX_UAT_CLASS_FWBUF_RO), AGX_EUNRESOLVED);
    f.os.alloc_coherent = race_real_alloc;
    CHECK_EQ(s2page[0], 0xdead4003ULL);
    CHECK(u.shl2_l3[0] == l3 && l3 != NULL); /* the earlier call's page is neither freed nor forgotten */
    CHECK(d0 != 0);
    CHECK(u.shl2_l3[1] == NULL && s2page[1] == 0);
    CHECK_EQ(f.live_allocs, live); /* the new page of entry 1 is back, the earlier one stays */
}

TEST(slot2_map_entry_already_our_descriptor_is_linked_not_freed) {
    uint64_t pa = 0;

    setup_slot2();
    race_arm(3, 0, 1); /* value 1: the writer stores exactly the descriptor of the page just allocated (link returns OK, installed false) */
    CHECK_EQ(agx_uat_map(&u, S2 + AGX_UAT_PAGE, PA_RO, AGX_UAT_PAGE, AGX_UAT_CLASS_FWBUF_RO), AGX_OK);
    f.os.alloc_coherent = race_real_alloc;
    CHECK(u.shl2_l3[0] != NULL);
    CHECK_EQ(s2page[0], agx_uat_shl2_table_desc(u.shl2_l3_pa[0])); /* the page the shared L2 names is still alive and ours */
    CHECK(fake_uat_walk(&u, 0, S2 + AGX_UAT_PAGE, &pa, NULL));
    CHECK_EQ(pa, PA_RO);
}

TEST(slot2_map_refuses_class_a_and_normal) {
    static const enum agx_uat_class not_slot2[] = {AGX_UAT_CLASS_FW, AGX_UAT_CLASS_FW_NEG, AGX_UAT_CLASS_SHARED_RW_B8, AGX_UAT_CLASS_NORMAL};
    static const enum agx_uat_class fw_cls[] = {AGX_UAT_CLASS_SHARED_RW, AGX_UAT_CLASS_FWBUF_RO, AGX_UAT_CLASS_FWBUF_RW, AGX_UAT_CLASS_FW_MMIO};
    unsigned live;

    setup_slot2();
    live = f.live_allocs;
    for (unsigned i = 0; i < 4; i++) {
        CHECK_EQ(agx_uat_slot2_flags(not_slot2[i]), 0);
        CHECK_EQ(agx_uat_map(&u, S2 + AGX_UAT_PAGE, PA_RO, AGX_UAT_PAGE, not_slot2[i]), AGX_EINVAL);
    }
    CHECK_EQ(agx_uat_map(&u, S2 + AGX_UAT_PAGE, PA_RO, AGX_UAT_PAGE, AGX_UAT_CLASS_COUNT), AGX_EINVAL);
    CHECK_EQ(agx_uat_slot2_flags(AGX_UAT_CLASS_SHARED_RW), 0x3);
    CHECK_EQ(agx_uat_slot2_flags(AGX_UAT_CLASS_FWBUF_RW), 0xb);
    CHECK_EQ(agx_uat_slot2_flags(AGX_UAT_CLASS_FWBUF_RO), 0x9);
    CHECK_EQ(agx_uat_slot2_flags(AGX_UAT_CLASS_FW_MMIO), 0x7);
    /* bad geometry in slot 2: unaligned VA, PA or length, PA outside 42 bits, a range that leaves slot 2 */
    CHECK_EQ(agx_uat_map(&u, S2 + 0x1000, PA_RO, AGX_UAT_PAGE, AGX_UAT_CLASS_FWBUF_RO), AGX_EINVAL);
    CHECK_EQ(agx_uat_map(&u, S2, PA_RO + 0x1000, AGX_UAT_PAGE, AGX_UAT_CLASS_FWBUF_RO), AGX_EINVAL);
    CHECK_EQ(agx_uat_map(&u, S2, PA_RO, 0x1000, AGX_UAT_CLASS_FWBUF_RO), AGX_EINVAL);
    CHECK_EQ(agx_uat_map(&u, S2, PA_RO, 0, AGX_UAT_CLASS_FWBUF_RO), AGX_EINVAL);
    CHECK_EQ(agx_uat_map(&u, S2, 1ULL << 42, AGX_UAT_PAGE, AGX_UAT_CLASS_FWBUF_RO), AGX_EINVAL);
    CHECK_EQ(agx_uat_map(&u, AGX_FWCPU_SLOT2_END - AGX_UAT_PAGE, PA_RO, 2 * AGX_UAT_PAGE, AGX_UAT_CLASS_FWBUF_RO), AGX_EINVAL);
    CHECK_EQ(agx_uat_map(&u, 0xfffffc1000000000ULL, PA_RO, AGX_UAT_PAGE, AGX_UAT_CLASS_FWBUF_RO), AGX_EINVAL); /* root entry 1 */
    /* the firmware classes in bank 1 outside slot 2 (the 43-bit UAT form) are refused: the firmware CPU cannot reach them */
    for (unsigned i = 0; i < 4; i++)
        CHECK_EQ(agx_uat_map(&u, 1ULL << 42 | VA(5, 7, 9), PA_RO, AGX_UAT_PAGE, fw_cls[i]), AGX_EINVAL);
    /* and nothing reaches the driver's bank-1 root entry 2 through the 43-bit form of slot 2, whatever the class */
    CHECK_EQ(agx_uat_map(&u, 0x42000004000ULL, PA_RO, AGX_UAT_PAGE, AGX_UAT_CLASS_FW), AGX_EUNRESOLVED);
    CHECK_EQ(agx_uat_map(&u, 0x41fffffc000ULL, PA_RO, 2 * AGX_UAT_PAGE, AGX_UAT_CLASS_NORMAL), AGX_EUNRESOLVED);
    CHECK_EQ(u.root[1][2], 0);
    CHECK(u.pde[1][2] == NULL);
    CHECK_EQ(f.live_allocs, live);
    CHECK(s2page_zero_except(AGX_UAT_SHL2_ENTRIES, AGX_UAT_SHL2_ENTRIES));
    /* bank 0 keeps every class (the WDDM segment maps there) */
    CHECK_EQ(agx_uat_map(&u, VA(5, 7, 9), PA_RO, AGX_UAT_PAGE, AGX_UAT_CLASS_SHARED_RW), AGX_OK);
}

TEST(slot2_grow_only_when_fw_live) {
    uint64_t leaf = 0, leaf2 = 0, d0;

    setup_slot2();
    CHECK_EQ(agx_uat_map(&u, S2 + AGX_UAT_PAGE, PA_RO, AGX_UAT_PAGE, AGX_UAT_CLASS_FWBUF_RO), AGX_OK);
    CHECK(fake_uat_walk(&u, 0, S2 + AGX_UAT_PAGE, NULL, &leaf));
    d0 = s2page[0];
    u.fw_live = true;
    CHECK_EQ(agx_uat_unmap(&u, S2 + AGX_UAT_PAGE, AGX_UAT_PAGE), AGX_EUNRESOLVED); /* grow-only (Ruling D-11) */
    CHECK_EQ(agx_uat_map(&u, S2 + AGX_UAT_PAGE, PA_RO + 8 * AGX_UAT_PAGE, AGX_UAT_PAGE, AGX_UAT_CLASS_FWBUF_RO), AGX_EUNRESOLVED); /* no replace */
    CHECK(fake_uat_walk(&u, 0, S2 + AGX_UAT_PAGE, NULL, &leaf2));
    CHECK_EQ(leaf2, leaf);
    CHECK_EQ(agx_uat_shl2_unlink_all(&u), AGX_EUNRESOLVED); /* an L3 page the driver linked is never unlinked while the firmware is live */
    CHECK_EQ(s2page[0], d0);
    CHECK_EQ(agx_uat_map(&u, S2 + 2 * AGX_UAT_PAGE, PA_RO + AGX_UAT_PAGE, AGX_UAT_PAGE, AGX_UAT_CLASS_FWBUF_RO), AGX_OK); /* growing works */
    /* before live (a host test only) the same calls go through: the leaf is cleared, the L3 page stays linked until unlink_all */
    u.fw_live = false;
    CHECK_EQ(agx_uat_unmap(&u, S2 + AGX_UAT_PAGE, AGX_UAT_PAGE), AGX_OK);
    CHECK(!fake_uat_walk(&u, 0, S2 + AGX_UAT_PAGE, NULL, NULL));
    CHECK_EQ(s2page[0], d0);
    CHECK_EQ(agx_uat_unmap(&u, S2 + AGX_UAT_PAGE, 0), AGX_EINVAL);
    CHECK_EQ(agx_uat_unmap(&u, AGX_FWCPU_SLOT2_END - AGX_UAT_PAGE, 2 * AGX_UAT_PAGE), AGX_EINVAL);
    /* unlink_all puts back the zero it found and leaves an entry that is not the driver's any more */
    CHECK_EQ(agx_uat_map(&u, S2_FW9, PA_RO, AGX_UAT_PAGE, AGX_UAT_CLASS_SHARED_RW), AGX_OK);
    s2page[0x60] ^= 0x8000;
    CHECK_EQ(agx_uat_shl2_unlink_all(&u), AGX_OK);
    CHECK_EQ(s2page[0], 0);
    CHECK(s2page[0x60] != 0); /* changed by someone else: left alone */
    CHECK(u.shl2_l3[0] == NULL && u.shl2_l3[0x60] == NULL);
    CHECK(!fake_uat_walk(&u, 0, S2 + 2 * AGX_UAT_PAGE, NULL, NULL));
    CHECK_EQ(agx_uat_shl2_unlink_all(NULL), AGX_EINVAL);
}

/* ---- A8-SWITCH (final-review-4 L-1; design note A8-SWITCH (b)): the shared-L2 CPU view is a map_phys mapping, no-cache on Windows
 * (MmMapIoSpaceEx PAGE_NOCACHE). On it the driver uses aligned 64-bit loads and stores and a DSB only: no agx_dcache_clean (the glue's
 * routine knows only coherent blocks and logged one line per entry), no compare-and-swap, no exclusive pair, no LSE atomic, whose behaviour
 * on that memory type is UNRESOLVED. The L3 pages and leaves are driver memory and keep their cleans. ---- */
static const uint8_t *view_lo, *view_hi;
static unsigned view_cleans;

static void view_clean_hook(fake_os *ff, const void *va, size_t bytes)
{
    const uint8_t *p = va;

    (void)ff;
    if (p < view_hi && p + bytes > view_lo)
        view_cleans++;
}

TEST(shl2_view_gets_no_cache_maintenance_from_map_or_unlink) {
    setup_slot2();
    view_lo = (const uint8_t *)s2page;
    view_hi = view_lo + sizeof s2page;
    view_cleans = 0;
    f.on_clean = view_clean_hook;
    CHECK_EQ(agx_uat_map(&u, S2 + AGX_UAT_PAGE, PA_RO, AGX_UAT_PAGE, AGX_UAT_CLASS_FWBUF_RO), AGX_OK);
    CHECK_EQ(agx_uat_map(&u, S2_FW9, PA_RO, 0x4000000, AGX_UAT_CLASS_SHARED_RW), AGX_OK); /* 64 MiB: shared-L2 entries 0x60 and 0x61 */
    CHECK(s2page[0] != 0 && s2page[0x60] != 0 && s2page[0x61] != 0);
    CHECK(f.cleans > 0);         /* the driver's L3 pages and leaves are still cleaned */
    CHECK_EQ(view_cleans, 0);    /* but nothing on the view */
    CHECK_EQ(agx_uat_shl2_unlink_all(&u), AGX_OK);
    CHECK(s2page_zero_except(AGX_UAT_SHL2_ENTRIES, AGX_UAT_SHL2_ENTRIES));
    CHECK_EQ(view_cleans, 0);
    CHECK(strstr(f.last_log, "dcache_clean") == NULL);
    f.on_clean = NULL;
}

/* The body of one function of a source text, from its signature to the first line that is a lone closing brace. */
static char *body_of(const char *src, const char *sig)
{
    const char *s = src ? strstr(src, sig) : NULL;
    const char *e = s ? strstr(s, "\n}\n") : NULL;
    char *out;

    if (!e)
        return NULL;
    out = malloc((size_t)(e - s) + 4);
    memcpy(out, s, (size_t)(e - s) + 3);
    out[(e - s) + 3] = 0;
    return out;
}

TEST(shl2_code_has_no_atomic_read_modify_write_and_no_clean_on_the_view) {
    static const char *const rmw[] = {"cas64", "_InterlockedCompareExchange", "_InterlockedExchange", "__atomic_", "__sync_bool_compare_and_swap",
                                      "__sync_val_compare_and_swap", "__ldxr", "__stxr", "__ldaxr", "__stlxr"};
    char *src = slurp(AGX_CORE_DIR "/agx_uat.c");
    char *link = body_of(src, "agx_status agx_uat_shl2_link(");
    char *unlink = body_of(src, "agx_status agx_uat_shl2_unlink_all(");
    char *map = body_of(src, "static agx_status slot2_map(struct agx_uat *uat, uint64_t va, uint64_t pa, uint64_t len, enum agx_uat_class cls)\n{");

    CHECK(src != NULL);
    CHECK(link != NULL);
    CHECK(unlink != NULL);
    CHECK(map != NULL);
    for (unsigned i = 0; src && i < sizeof rmw / sizeof rmw[0]; i++)
        CHECK(strstr(src, rmw[i]) == NULL); /* not in the shared-L2 code, and not anywhere else in agx_uat.c either */
    /* the store is followed by the full-system barrier and a read-back, in both the link and the unlink */
    CHECK(link && strstr(link, "shl2_dsb();") != NULL);
    CHECK(unlink && strstr(unlink, "shl2_dsb();") != NULL);
    /* the order inside the bodies: store < barrier < read-back (A8-SWITCH fix 1, M-1b) */
    {
        const char *a = link ? strstr(link, "shl2_store(shl2, idx, want);") : NULL;
        const char *b = a ? strstr(a, "shl2_dsb();") : NULL;
        const char *c = b ? strstr(b, "if (shl2_load(shl2, idx) != want)") : NULL;

        CHECK(a && b && c);
        a = unlink ? strstr(unlink, "shl2_store(uat->shl2, i, 0);") : NULL;
        b = a ? strstr(a, "shl2_dsb();") : NULL;
        c = b ? strstr(b, "cur = shl2_load(uat->shl2, i);") : NULL;
        CHECK(a && b && c && strstr(c, "if (cur != 0)") != NULL);
    }
    /* the slot-2 map never frees the page of an entry whose descriptor was stored (M-1): no free and no drop in the installed branch */
    {
        const char *a = map ? strstr(map, "if (installed) {") : NULL;
        const char *e = a ? strstr(a, "} else {") : NULL;

        CHECK(a && e);
        if (a && e) {
            char *seg = malloc((size_t)(e - a) + 1);

            memcpy(seg, a, (size_t)(e - a));
            seg[e - a] = 0;
            CHECK(strstr(seg, "agx_free_coherent") == NULL);
            CHECK(strstr(seg, "s2_drop_new") == NULL);
            free(seg);
        }
    }
    /* no clean of the view: neither &uat->shl2[ nor &shl2[ is ever handed to agx_dcache_clean */
    CHECK(src && strstr(src, "agx_dcache_clean(uat->os, &uat->shl2[") == NULL);
    CHECK(link && strstr(link, "agx_dcache_clean") == NULL);
    CHECK(unlink && strstr(unlink, "agx_dcache_clean") == NULL);
    free(map);
    free(unlink);
    free(link);
    free(src);
}

/* A8-SWITCH fix 1: a foreign store right after ours (the DSB hook) */
extern void (*agx_uat_host_dsb_hook)(void);
static unsigned hook_idx;
static uint64_t hook_val;
static uint64_t hook_seen; /* the descriptor the driver stored, as the hook found it before overwriting */
static void hook_foreign_store(void)
{
    agx_uat_host_dsb_hook = NULL;
    hook_seen = s2page[hook_idx];
    s2page[hook_idx] = hook_val;
}

TEST(shl2_link_overwritten_after_store_reports_installed_true) {
    static uint64_t page[AGX_UAT_SHL2_ENTRIES];
    bool inst = false;
    unsigned idx = 0;

    memset(page, 0, sizeof page);
    CHECK_EQ(agx_uat_shl2_index(0xfffffc20c0004000ULL, &idx), AGX_OK);
    hook_idx = idx;
    hook_val = 0xdead4003ULL;
    /* the hook writes to s2page, so link on s2page */
    memset(s2page, 0, sizeof s2page);
    agx_uat_host_dsb_hook = hook_foreign_store;
    CHECK_EQ(agx_uat_shl2_link(s2page, 0xfffffc20c0004000ULL, 0x812344000ULL, &inst), AGX_EUNRESOLVED);
    CHECK(inst); /* stored, then overwritten: not "never stored" */
    CHECK_EQ(s2page[idx], 0xdead4003ULL); /* left as it is */
    agx_uat_host_dsb_hook = NULL;
}

static void overwritten_map(bool live)
{
    unsigned allocs;

    setup_slot2();
    u.fw_live = live;
    hook_idx = 0;
    hook_val = 0xdead4003ULL;
    allocs = f.live_allocs;
    hook_seen = 0;
    agx_uat_host_dsb_hook = hook_foreign_store;
    CHECK_EQ(agx_uat_map(&u, S2 + AGX_UAT_PAGE, PA_RO, AGX_UAT_PAGE, AGX_UAT_CLASS_FWBUF_RO), AGX_EUNRESOLVED);
    agx_uat_host_dsb_hook = NULL;
    CHECK_EQ(s2page[0], 0xdead4003ULL);
    CHECK(u.shl2_l3 != NULL && u.shl2_l3[0] == NULL); /* forgotten */
    CHECK_EQ(u.shl2_l3_pa[0], 0);
    CHECK_EQ(f.live_allocs, allocs + 3); /* two mirrors and the L3 page, which is kept (leaked), not freed */
    CHECK(strstr(f.last_log, "kept") != NULL);
    CHECK(strstr(f.last_log, "nothing more written") == NULL);
    /* A9-L1: the page is not only forgotten, the core tells the OS layer to keep it, so the glue's teardown (agx_os_wdm_free_all, run before
     * fw_live too) skips it: exactly one block is marked, of one UAT page, and a free-all of the unmarked blocks leaves it alive and untouched */
    CHECK_EQ(f.keep_calls, 1);
    {
        unsigned kept = 0;

        for (unsigned i = 0; i < f.nblocks; i++)
            if (f.blocks[i].kept) {
                kept++;
                CHECK_EQ(f.blocks[i].bytes, AGX_UAT_PAGE);
            }
        CHECK_EQ(kept, 1);
        /* M-1 (fix 1): the marked block is the very L3 page the driver linked (its PA is in the descriptor the hook saw), not a mirror page */
        for (unsigned i = 0; i < f.nblocks; i++)
            if (f.blocks[i].kept) {
                CHECK(hook_seen != 0);
                CHECK_EQ(agx_uat_shl2_table_desc(f.blocks[i].pa), hook_seen);
                CHECK(f.blocks[i].va != (void *)u.shl2_l3 && f.blocks[i].va != (void *)u.shl2_l3_pa);
            }
        (void)fake_os_free_unkept(&f);
        CHECK_EQ(f.nblocks, 1);
        CHECK(f.blocks[0].kept);
        CHECK_EQ(f.live_allocs, 1);
        for (unsigned i = 0; i < AGX_UAT_PAGE / 8; i++)
            CHECK_EQ(((const uint64_t *)f.blocks[0].va)[i], 0); /* the empty L3 page a walker may have followed is still there, still empty */
    }
}

TEST(slot2_map_overwritten_after_store_never_frees_the_l3_page) { overwritten_map(false); }
TEST(slot2_map_overwritten_after_store_never_frees_the_l3_page_while_fw_live) { overwritten_map(true); }

/* A9-L1: an agx_os without keep_coherent (NULL op): the core still forgets and never frees the page, and does not call through NULL */
TEST(slot2_map_overwritten_after_store_without_a_keep_op_still_never_frees_the_l3_page) {
    unsigned allocs;

    setup_slot2();
    f.os.keep_coherent = NULL;
    hook_idx = 0;
    hook_val = 0xdead4003ULL;
    allocs = f.live_allocs;
    hook_seen = 0;
    agx_uat_host_dsb_hook = hook_foreign_store;
    CHECK_EQ(agx_uat_map(&u, S2 + AGX_UAT_PAGE, PA_RO, AGX_UAT_PAGE, AGX_UAT_CLASS_FWBUF_RO), AGX_EUNRESOLVED);
    agx_uat_host_dsb_hook = NULL;
    CHECK(u.shl2_l3 != NULL && u.shl2_l3[0] == NULL);
    CHECK_EQ(f.keep_calls, 0);
    CHECK_EQ(f.live_allocs, allocs + 3);
}

/* A9-L1: a clean map keeps nothing */
TEST(slot2_map_clean_keeps_no_block) {
    setup_slot2();
    CHECK_EQ(agx_uat_map(&u, S2 + AGX_UAT_PAGE, PA_RO, AGX_UAT_PAGE, AGX_UAT_CLASS_FWBUF_RO), AGX_OK);
    CHECK_EQ(f.keep_calls, 0);
}

TEST(shl2_unlink_foreign_store_after_ours_is_logged_and_left) {
    setup_slot2();
    CHECK_EQ(agx_uat_map(&u, S2 + AGX_UAT_PAGE, PA_RO, AGX_UAT_PAGE, AGX_UAT_CLASS_FWBUF_RO), AGX_OK);
    hook_idx = 0;
    hook_val = 0xdead4003ULL;
    agx_uat_host_dsb_hook = hook_foreign_store;
    CHECK_EQ(agx_uat_shl2_unlink_all(&u), AGX_OK);
    agx_uat_host_dsb_hook = NULL;
    CHECK_EQ(s2page[0], 0xdead4003ULL);
    CHECK(strstr(f.last_log, "left as it is") != NULL); /* the unlink's own log is the last one */
}

/* S1-B: a UAT table page at or above the Windows-owned-RAM top is refused. A bound installed before
 * agx_uat_init is kept (bring-up installs it there) and the GPTBAT/root allocations fail closed; a
 * bound installed later stops the next map-time table allocation. Both fail with AGX_ENOMEM and
 * free what they took. */
TEST(uat_refuses_table_pages_above_the_winram_top) {
    struct agx_uat ub;

    fake_os_init(&f);
    ub.winram_top = 0x1000; /* every coherent PA is above this; kept across agx_uat_init */
    CHECK_EQ(agx_uat_init(&ub, &f.os), AGX_ENOMEM);
    CHECK_EQ(f.live_allocs, 0);

    setup(); /* the normal fixture: no bound */
    u.winram_top = 0x1000; /* installed after init: the next map-time table allocation is refused */
    CHECK_EQ(agx_uat_map(&u, VA(5, 7, 9), PA0, AGX_UAT_PAGE, AGX_UAT_CLASS_FW), AGX_ENOMEM);
    u.winram_top = 0; /* leave the shared fixture as setup() made it */
}

/* the same init and map with the bound above every allocation are unchanged */
TEST(uat_passes_with_the_winram_bound_above_every_page) {
    struct agx_uat ub;

    fake_os_init(&f);
    ub.winram_top = UINT64_MAX; /* kept across agx_uat_init */
    CHECK_EQ(agx_uat_init(&ub, &f.os), AGX_OK);
    CHECK_EQ(agx_uat_map(&ub, VA(5, 7, 9), PA0, AGX_UAT_PAGE, AGX_UAT_CLASS_FW), AGX_OK);
    CHECK_EQ(f.live_allocs, 6); /* GPTBAT, both roots, the PDE, the mirror and the leaf of one map */
}

/* ---- gate 7: user contexts with their own tables ---- */
static struct agx_uat cu1, cu2;
static unsigned tlbi_calls;
static uint64_t tlbi_operand;
static void test_tlbi(agx_os *os, uint64_t operand)
{
    (void)os;
    tlbi_calls++;
    tlbi_operand = operand;
}

static void ctx_setup(void)
{
    setup_owned();
    CHECK_EQ(agx_uat_ctx_init(&cu1, &u, &f.os), AGX_OK);
    CHECK_EQ(agx_uat_ctx_init(&cu2, &u, &f.os), AGX_OK);
    tlbi_calls = 0;
    tlbi_operand = 0;
}

TEST(ctx_record_is_the_sptm_format_own_bank0_root_shared_bank1_root) {
    uint64_t r1[2], r2[2];

    ctx_setup();
    CHECK(cu1.root_pa[0] != u.root_pa[0] && cu1.root_pa[0] != cu2.root_pa[0]);
    CHECK_EQ(cu1.root_pa[1], u.root_pa[1]); /* every context carries the same kernel half */
    CHECK_EQ(cu2.root_pa[1], u.root_pa[1]);
    CHECK(cu1.gptbat == NULL);
    agx_uat_ctx_record(&cu1, 1, r1);
    agx_uat_ctx_record(&cu2, 2, r2);
    CHECK_EQ(r1[0], (cu1.root_pa[0] & ~(AGX_UAT_PAGE - 1)) | 1ull << 48 | 1);
    CHECK_EQ(r1[1], (u.root_pa[1] & ~(AGX_UAT_PAGE - 1)) | 1ull << 48 | 1);
    CHECK_EQ(r2[0], (cu2.root_pa[0] & ~(AGX_UAT_PAGE - 1)) | 2ull << 48 | 1);
    CHECK_EQ(r2[1], (u.root_pa[1] & ~(AGX_UAT_PAGE - 1)) | 2ull << 48 | 1);
    CHECK_EQ(agx_uat_tlbi_asid_operand(2), 2ull << 48);
}

TEST(ctx_install_writes_the_slot_and_only_the_selected_invalidates) {
    uint64_t r[2];
    size_t n;
    const struct fake_os_write *w;

    ctx_setup();
    /* none: the SPTM install issues no invalidate */
    CHECK_EQ(agx_uat_ctx_install(&dev, &cu1, 1, AGX_UAT_INV_NONE, 0, test_tlbi), AGX_OK);
    agx_uat_ctx_record(&cu1, 1, r);
    CHECK_EQ(iboot_table[2], r[0]);
    CHECK_EQ(iboot_table[3], r[1]);
    CHECK_EQ(unmap_calls, 1);
    CHECK_EQ(iboot_table[0] | iboot_table[1], 0);
    (void)fake_os_writes(&f, &n);
    CHECK_EQ(n, 0);
    CHECK_EQ(tlbi_calls, 0);
    /* register only, with flags */
    CHECK_EQ(agx_uat_ctx_install(&dev, &cu2, 2, AGX_UAT_INV_REG, 0x5, test_tlbi), AGX_OK);
    w = fake_os_writes(&f, &n);
    CHECK_EQ(n, 1);
    CHECK_EQ(w[0].addr, GFX + 0xd08030);
    CHECK_EQ(w[0].value, (2u << 8) | 5u);
    CHECK_EQ(tlbi_calls, 0);
    agx_uat_ctx_record(&cu2, 2, r);
    CHECK_EQ(iboot_table[4], r[0]);
    CHECK_EQ(iboot_table[5], r[1]);
    CHECK_EQ(iboot_table[2] >> 48 & 0x7fff, 1); /* ctx 1 untouched */
    /* CPU TLBI only: no register write, operand ASID << 48 */
    CHECK_EQ(agx_uat_ctx_install(&dev, &cu1, 1, AGX_UAT_INV_CPU, 0, test_tlbi), AGX_OK); /* same record again: accepted */
    w = fake_os_writes(&f, &n);
    CHECK_EQ(n, 1);
    CHECK_EQ(tlbi_calls, 1);
    CHECK_EQ(tlbi_operand, 1ull << 48);
    /* CPU invalidate without a callback is a refusal */
    CHECK_EQ(agx_uat_ctx_invalidate(&dev, 3, AGX_UAT_INV_CPU, 0, NULL), AGX_EINVAL);
    /* slot 0 is the kernel's, 64 is past the table */
    CHECK_EQ(agx_uat_ctx_install(&dev, &cu1, 0, 0, 0, NULL), AGX_EINVAL);
    CHECK_EQ(agx_uat_ctx_install(&dev, &cu1, 64, 0, 0, NULL), AGX_EINVAL);
}

TEST(ctx_install_refuses_a_foreign_record_unless_replace_then_clears_valid_bits_first) {
    uint64_t r[2];

    ctx_setup();
    iboot_table[2] = 0x1234000ull << 4 | 1ull << 48 | 1;
    iboot_table[3] = 0x5678000ull << 4 | 1ull << 48 | 1;
    CHECK_EQ(agx_uat_ctx_install(&dev, &cu1, 1, AGX_UAT_INV_NONE, 0, NULL), AGX_EUNRESOLVED);
    CHECK_EQ(iboot_table[2], 0x1234000ull << 4 | 1ull << 48 | 1);
    CHECK_EQ(agx_uat_ctx_install(&dev, &cu1, 1, AGX_UAT_INV_REPLACE | AGX_UAT_INV_CPU, 0, test_tlbi), AGX_OK);
    CHECK_EQ(tlbi_calls, 2); /* once after the remove step, once after the install */
    agx_uat_ctx_record(&cu1, 1, r);
    CHECK_EQ(iboot_table[2], r[0]);
    CHECK_EQ(iboot_table[3], r[1]);
}

TEST(ctx_remove_clears_the_valid_bits_of_one_slot_then_runs_the_selected_invalidate_and_frees_nothing) {
    uint64_t r1[2], r2[2];
    size_t n;
    const struct fake_os_write *w;

    ctx_setup();
    CHECK_EQ(agx_uat_ctx_install(&dev, &cu1, 1, AGX_UAT_INV_NONE, 0, test_tlbi), AGX_OK);
    CHECK_EQ(agx_uat_ctx_install(&dev, &cu2, 2, AGX_UAT_INV_NONE, 0, test_tlbi), AGX_OK);
    agx_uat_ctx_record(&cu1, 1, r1);
    agx_uat_ctx_record(&cu2, 2, r2);
    CHECK_EQ(iboot_table[2] & 1, 1);
    CHECK_EQ(agx_uat_ctx_remove(&dev, &cu1, 1, AGX_UAT_INV_CPU, 0, test_tlbi), AGX_OK);
    CHECK_EQ(iboot_table[2] & 1, 0);
    CHECK_EQ(iboot_table[3] & 1, 0);
    CHECK_EQ(iboot_table[2], (uint32_t)r1[0] & ~1u); /* the SPTM remove step: (u32)record & ~1, the same expression as the replace branch of the install */
    CHECK_EQ(iboot_table[3], (uint32_t)r1[1] & ~1u);
    CHECK_EQ(tlbi_calls, 1);
    CHECK_EQ(tlbi_operand, 1ull << 48);
    CHECK_EQ(iboot_table[4], r2[0]); /* the other context is untouched */
    CHECK_EQ(iboot_table[5], r2[1]);
    CHECK(cu1.root[0] != NULL); /* nothing freed: the tables stay with the caller */
    /* removing it again is harmless; the register invalidate writes 0xd08030 once */
    (void)fake_os_writes(&f, &n);
    CHECK_EQ(agx_uat_ctx_remove(&dev, &cu1, 1, AGX_UAT_INV_REG, 0, test_tlbi), AGX_OK);
    w = fake_os_writes(&f, &n);
    CHECK(n >= 1 && w[n - 1].addr == GFX + 0xd08030 && w[n - 1].value == (1u << 8));
    CHECK_EQ(iboot_table[2] & 1, 0);
    /* a new context in the freed slot: the stale record differs, so the install needs REPLACE (the monitor's `agxfw render 20 3` passes mode 6) */
    CHECK_EQ(agx_uat_ctx_install(&dev, &cu1, 1, AGX_UAT_INV_NONE, 0, NULL), AGX_EUNRESOLVED); /* the removed record (low 32 bits, valid clear) is not the new one */
    CHECK_EQ(agx_uat_ctx_install(&dev, &cu1, 1, AGX_UAT_INV_REPLACE, 0, NULL), AGX_OK);
    CHECK_EQ(iboot_table[2], r1[0]);
    CHECK_EQ(agx_uat_ctx_remove(&dev, &cu1, 0, 0, 0, NULL), AGX_OK); /* ctx 0 (task E, AGX_STOP_CTX0_CLEAR) is allowed; its record here reads zero: left alone, no invalidate */
    CHECK_EQ(agx_uat_ctx_remove(&dev, &cu1, 64, 0, 0, NULL), AGX_EINVAL);
    CHECK_EQ(agx_uat_ctx_remove(&dev, &cu1, 1, AGX_UAT_INV_CPU, 0, NULL), AGX_EINVAL); /* a CPU invalidate without a callback */
}

TEST(two_contexts_map_the_same_va_to_their_own_pages_and_a_va_of_one_is_unmapped_in_the_other) {
    static uint64_t gp[2 * 64];
    const uint64_t va = 0x10040020000ull, only2 = 0x10040080000ull, pa1 = 0x800010000ull, pa2 = 0x800020000ull, pa3 = 0x800030000ull;
    uint64_t pa, r[2];

    ctx_setup();
    CHECK_EQ(agx_uat_map(&cu1, va, pa1, AGX_UAT_PAGE, AGX_UAT_CLASS_GPU_RW), AGX_OK);
    CHECK_EQ(agx_uat_map(&cu2, va, pa2, AGX_UAT_PAGE, AGX_UAT_CLASS_GPU_RW), AGX_OK);
    CHECK_EQ(agx_uat_map(&cu2, only2, pa3, AGX_UAT_PAGE, AGX_UAT_CLASS_GPU_RW), AGX_OK);
    memset(gp, 0, sizeof gp);
    agx_uat_ctx_record(&cu1, 1, r);
    gp[2] = r[0];
    gp[3] = r[1];
    cu1.gptbat = gp;
    agx_uat_ctx_record(&cu2, 2, r);
    gp[4] = r[0];
    gp[5] = r[1];
    cu2.gptbat = gp;
    CHECK(fake_uat_walk(&cu1, 1, va, &pa, NULL));
    CHECK_EQ(pa, pa1);
    CHECK(fake_uat_walk(&cu2, 2, va, &pa, NULL));
    CHECK_EQ(pa, pa2);
    CHECK(fake_uat_walk(&cu2, 2, only2, &pa, NULL));
    CHECK_EQ(pa, pa3);
    CHECK(!fake_uat_walk(&cu1, 1, only2, &pa, NULL)); /* mapped only in ctx 2 */
    CHECK(!fake_uat_walk(&u, 0, va, &pa, NULL));        /* and ctx 0 has neither */
    cu1.gptbat = cu2.gptbat = NULL;
}
