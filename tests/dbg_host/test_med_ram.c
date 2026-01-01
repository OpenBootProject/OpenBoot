// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* med_ram.h: the mediator's guest RAM ranges outlive the function that prepared it (nvme_med_init keeps the pointer, med_dma_ok reads it on every guest IO). */
#include <string.h>
#include "dbg_test.h"
#include "med_ram.h"
#include "nvme_med.h"

static struct med_ram_store store;

/* the caller of el2_nvme_med_prepare: its range is a local of a function that returns long before the guest runs */
__attribute__((noinline)) static bool prepare_from_a_frame(u64 base, u64 size)
{
    const struct med_range ram[1] = {{base, size}};

    return med_ram_store_set(&store, ram, 1);
}

__attribute__((noinline)) static void reuse_the_stack(void)
{
    volatile u8 junk[1024];

    memset((void *)junk, 0xff, sizeof junk);
}

TEST(ram_ranges_outlive_the_frame_that_prepared_them) {
    static struct nvme_med m;
    struct nvme_med_hw hw = {0};
    struct nvme_med_guest g = {0};
    struct nvme_med_cfg c = {0};

    CHECK(prepare_from_a_frame(0x800000000ull, 0x40000000ull));
    reuse_the_stack();
    c.ram = store.r;
    c.n_ram = store.n;
    c.lba_bytes = 4096;
    nvme_med_init(&m, &c, &hw, &g);
    reuse_the_stack();
    CHECK(med_dma_ok(&m.cfg, 0x800000000ull, 4096));
    CHECK(med_dma_ok(&m.cfg, 0x83fffe000ull, 4096));
    CHECK(!med_dma_ok(&m.cfg, 0x7fffff000ull, 4096));       /* below guest RAM */
    CHECK(!med_dma_ok(&m.cfg, 0x840000000ull, 4096));       /* above it */
    CHECK(!med_dma_ok(&m.cfg, 0x83ffff000ull, 8192));       /* straddles the top */
}

TEST(a_set_of_ranges_is_copied_whole_and_a_bad_count_leaves_an_empty_store) {
    struct med_range two[2] = {{0x1000, 0x1000}, {0x9000, 0x2000}};
    struct med_range many[MED_RAM_MAX + 1] = {{0}};

    CHECK(med_ram_store_set(&store, two, 2));
    two[0].base = 0xdead;
    CHECK_EQ(store.n, 2);
    CHECK_EQ(store.r[0].base, 0x1000);
    CHECK_EQ(store.r[1].size, 0x2000);
    CHECK(!med_ram_store_set(&store, many, MED_RAM_MAX + 1));
    CHECK_EQ(store.n, 0);
    CHECK(!med_ram_store_set(&store, two, 0));
    CHECK_EQ(store.n, 0);
}
