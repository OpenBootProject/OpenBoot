// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include "agx_test.h"
#include "fake_os.h"

#define STATUS 0x204000000ULL

static fake_os f;

TEST(set32_then_rd32) {
    fake_os_init(&f);
    fake_os_set32(&f, STATUS, 0xdeadbeef);
    CHECK_EQ(agx_rd32(&f.os, STATUS), 0xdeadbeef);
    CHECK_EQ(agx_rd32(&f.os, STATUS + 4), 0);
}

TEST(write_log_records_wr64) {
    size_t n;

    fake_os_init(&f);
    agx_wr64(&f.os, STATUS + 0x10, 0x1122334455667788ULL);
    const struct fake_os_write *w = fake_os_writes(&f, &n);
    CHECK_EQ(n, 1);
    CHECK_EQ(w[0].addr, STATUS + 0x10);
    CHECK_EQ(w[0].value, 0x1122334455667788ULL);
    CHECK_EQ(w[0].width, 64);
    CHECK(fake_os_last_write(&f) == &w[0]);
    CHECK_EQ(fake_os_get32(&f, STATUS + 0x14), 0x11223344);
}

/* S1 hooks of agx_os: wrappers are NULL-safe, the fake implements all of them */
TEST(s1_hooks_fake_and_null_safety) {
    uint64_t pa = 0;
    void *blk, *m;
    agx_os bare = {0};

    fake_os_init(&f);
    blk = agx_alloc_coherent(&f.os, 64, 16, &pa);
    CHECK(blk != NULL);
    m = agx_map_phys(&f.os, pa + 8, 8);
    CHECK(m == (uint8_t *)blk + 8);
    CHECK(agx_map_phys(&f.os, 0x1000, 8) == NULL);
    agx_unmap_phys(&f.os, m, 8);
    CHECK_EQ(f.map_phys_calls, 2);
    CHECK_EQ(f.unmap_phys_calls, 1);
    agx_dcache_inval(&f.os, blk, 64);
    CHECK_EQ(f.invals, 1);
    CHECK_EQ(f.cleans, 0);
    CHECK_EQ(agx_now_ticks(&f.os), 0);
    CHECK_EQ(agx_tick_hz(&f.os), 24000000ULL);
    CHECK(agx_tlbi_asid(&f.os, 3ULL << 48));
    CHECK_EQ(f.tlbis, 1);
    CHECK_EQ(f.last_tlbi, 3ULL << 48);
    CHECK(!agx_faulted(&f.os));
    /* an agx_os without the hooks: nothing is called, the answers are the neutral ones */
    CHECK(agx_map_phys(&bare, 0x1000, 8) == NULL);
    agx_unmap_phys(&bare, NULL, 0);
    agx_dcache_inval(&bare, NULL, 0);
    CHECK_EQ(agx_now_ticks(&bare), 0);
    CHECK_EQ(agx_tick_hz(&bare), 0);
    CHECK(!agx_tlbi_asid(&bare, 1));
    CHECK(!agx_faulted(&bare));
}

static int polls;

static void ready_on_third_poll(fake_os *os, uint64_t addr)
{
    if (addr == STATUS && ++polls == 3)
        fake_os_set32(os, STATUS, 1);
}

TEST(read_hook_fires) {
    fake_os_init(&f);
    f.on_read = ready_on_third_poll;
    polls = 0;
    CHECK_EQ(agx_rd32(&f.os, STATUS), 0);
    CHECK_EQ(agx_rd32(&f.os, STATUS), 0);
    CHECK_EQ(agx_rd32(&f.os, STATUS), 1);
}

TEST(alloc_coherent_tags_pa) {
    uint64_t pa;

    fake_os_init(&f);
    uint32_t *p = agx_alloc_coherent(&f.os, 0x100, 0x4000, &pa);
    CHECK(p != NULL);
    CHECK_EQ((uintptr_t)p & 0x3fff, 0);
    CHECK_EQ(pa, (uintptr_t)p | FAKE_OS_PA_TAG);
    CHECK_EQ(p[0], 0);
    CHECK_EQ(f.live_allocs, 1);
    agx_free_coherent(&f.os, p, 0x100);
    CHECK_EQ(f.live_allocs, 0);
}

/* fake_os_pa_to_va maps a fake PA back into the live coherent block it came from (tagged and low_pa), refuses a range that leaves
 * the block or a block that was freed, and the udelay hook runs after the counters are updated. */
static unsigned hook_seen_udelays;
static void udelay_hook(fake_os *fk) { hook_seen_udelays = fk->udelays; }

TEST(pa_to_va_follows_live_blocks_only) {
    uint64_t pa;
    uint8_t *p;

    for (int low = 0; low < 2; low++) {
        fake_os_init(&f);
        f.low_pa = low;
        p = agx_alloc_coherent(&f.os, 0x4000, 0x4000, &pa);
        CHECK(p != NULL);
        CHECK(fake_os_pa_to_va(&f, pa, 0x4000) == p);
        CHECK(fake_os_pa_to_va(&f, pa + 0x123, 8) == p + 0x123);
        CHECK(fake_os_pa_to_va(&f, pa + 0x3ff8, 8) == p + 0x3ff8);
        CHECK(fake_os_pa_to_va(&f, pa + 0x3ff8, 9) == NULL); /* leaves the block */
        CHECK(fake_os_pa_to_va(&f, pa + 0x4001, 0) == NULL);
        CHECK(fake_os_pa_to_va(&f, pa - 1, 1) == NULL);
        agx_free_coherent(&f.os, p, 0x4000);
        CHECK(fake_os_pa_to_va(&f, pa, 1) == NULL);
    }
}

TEST(udelay_hook_runs_after_the_counters) {
    fake_os_init(&f);
    f.on_udelay = udelay_hook;
    hook_seen_udelays = 0;
    agx_udelay(&f.os, 10);
    CHECK_EQ(hook_seen_udelays, 1);
    CHECK_EQ(f.udelay_us, 10);
}
