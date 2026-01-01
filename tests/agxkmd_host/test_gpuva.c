// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* K3 of the fourth driver-night list: agx_gpuva_map / agx_gpuva_unmap (core/agx_gpuva.c): 4 KB page runs into 16 KiB UAT leaves of one user context, every refusal with its own reason, nothing written on a refusal */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "agx_test.h"
#include "fake_os.h"
#include "agx_gpuva.h"
#include "agx_chan.h"

static fake_os f;
static struct agx_uat base, cu;

static void setup(void)
{
    fake_os_init(&f);
    CHECK_EQ(agx_uat_init(&base, &f.os), AGX_OK);
    CHECK_EQ(agx_uat_ctx_init(&cu, &base, &f.os), AGX_OK);
}

static uint64_t leaf_pa(const struct agx_uat *u, uint64_t va)
{
    const unsigned top = va >> 36 & 63, pd = va >> 25 & 2047, pt = va >> 14 & 2047;
    uint64_t pa = 0;
    enum agx_uat_class cls;
    _Bool b1;

    if (!u->leaf[0][top] || !u->leaf[0][top][pd] || !agx_uat_pte_decode(u->leaf[0][top][pd][pt], &pa, &cls, &b1))
        return 0;
    return pa;
}

#define VA0 0x10000000ull /* 256 MiB, clear of the driver windows */

TEST(a_contiguous_run_of_16_4kb_pages_gives_four_leaves_in_one_stretch) {
    const struct agx_pfn_run r[1] = {{0x800000, 16}}; /* pfn 0x800000 = pa 0x800000000, 16 KiB aligned */
    struct agx_gpuva_res res;

    setup();
    CHECK_EQ(agx_gpuva_map(&cu, VA0, r, 1, AGX_UAT_CLASS_NORMAL, &res), AGX_OK);
    CHECK(res.why == AGX_GPUVA_OK && res.leaves == 4 && res.stretches == 1);
    for (unsigned i = 0; i < 4; i++)
        CHECK_EQ(leaf_pa(&cu, VA0 + i * 0x4000ull), 0x800000000ull + i * 0x4000ull);
    CHECK_EQ(leaf_pa(&cu, VA0 + 4 * 0x4000ull), 0);
    /* a mapped leaf is not replaced silently */
    CHECK_EQ(agx_gpuva_map(&cu, VA0 + 0x4000, r, 1, AGX_UAT_CLASS_NORMAL, &res), AGX_EINVAL);
    CHECK_EQ(res.why, AGX_GPUVA_E_MAPPED);
    CHECK_EQ(res.leaf, 0u);
    CHECK_EQ(res.bad_va, VA0 + 0x4000);
    CHECK_EQ(leaf_pa(&cu, VA0 + 4 * 0x4000ull), 0); /* nothing of the refused call was written */
    CHECK_EQ(agx_gpuva_unmap(&cu, VA0, 16, &res), AGX_OK);
    CHECK_EQ(res.leaves, 4u);
    CHECK_EQ(leaf_pa(&cu, VA0), 0);
    CHECK_EQ(agx_gpuva_map(&cu, VA0, r, 1, AGX_UAT_CLASS_NORMAL, &res), AGX_OK); /* mapped again after the unmap */
    CHECK_EQ(agx_gpuva_unmap(&cu, VA0 + 0x8000, 4, &res), AGX_OK); /* a part of it: one leaf */
    CHECK_EQ(leaf_pa(&cu, VA0 + 0x8000), 0);
    CHECK_EQ(leaf_pa(&cu, VA0 + 0xc000), 0x80000c000ull);
    CHECK_EQ(agx_gpuva_unmap(&cu, VA0 + 0x40000, 4, &res), AGX_OK); /* nothing mapped there: left alone */
}

TEST(runs_that_continue_each_other_merge_runs_that_do_not_make_stretches_and_a_leaf_may_span_two_continuing_runs) {
    struct agx_gpuva_res res;
    const struct agx_pfn_run a[2] = {{0x100, 4}, {0x104, 4}};       /* continues: one stretch of two leaves */
    const struct agx_pfn_run b[2] = {{0x100, 4}, {0x200, 4}};       /* gap: two stretches */
    const struct agx_pfn_run c[2] = {{0x100, 2}, {0x102, 2}};       /* one leaf made of two continuing runs */
    const struct agx_pfn_run d[3] = {{0x100, 6}, {0x106, 2}, {0x400, 4}}; /* a leaf spans runs 0 / 1, then a gap */

    setup();
    CHECK_EQ(agx_gpuva_map(&cu, VA0, a, 2, AGX_UAT_CLASS_NORMAL, &res), AGX_OK);
    CHECK(res.leaves == 2 && res.stretches == 1);
    CHECK_EQ(leaf_pa(&cu, VA0 + 0x4000), 0x104000ull);
    CHECK_EQ(agx_gpuva_map(&cu, VA0 + 0x100000, b, 2, AGX_UAT_CLASS_NORMAL, &res), AGX_OK);
    CHECK(res.leaves == 2 && res.stretches == 2);
    CHECK_EQ(leaf_pa(&cu, VA0 + 0x100000), 0x100000ull);
    CHECK_EQ(leaf_pa(&cu, VA0 + 0x104000), 0x200000ull);
    CHECK_EQ(agx_gpuva_map(&cu, VA0 + 0x200000, c, 2, AGX_UAT_CLASS_NORMAL, &res), AGX_OK);
    CHECK(res.leaves == 1 && res.stretches == 1);
    CHECK_EQ(leaf_pa(&cu, VA0 + 0x200000), 0x100000ull);
    CHECK_EQ(agx_gpuva_map(&cu, VA0 + 0x300000, d, 3, AGX_UAT_CLASS_NORMAL, &res), AGX_OK);
    CHECK(res.leaves == 3 && res.stretches == 2);
    CHECK_EQ(leaf_pa(&cu, VA0 + 0x300000), 0x100000ull);
    CHECK_EQ(leaf_pa(&cu, VA0 + 0x304000), 0x104000ull);
    CHECK_EQ(leaf_pa(&cu, VA0 + 0x308000), 0x400000ull);
}

TEST(every_refusal_has_its_own_reason_and_writes_nothing) {
    struct agx_gpuva_res res;
    const struct agx_pfn_run ok[1] = {{0x100, 8}};
    const struct agx_pfn_run misal[1] = {{0x101, 4}};
    const struct agx_pfn_run misal2[1] = {{0x100, 8}};
    const struct agx_pfn_run split[2] = {{0x100, 2}, {0x300, 2}};
    const struct agx_pfn_run split2[3] = {{0x100, 4}, {0x200, 2}, {0x300, 2}};
    const struct agx_pfn_run six[1] = {{0x100, 6}};
    const struct agx_pfn_run empty[1] = {{0x100, 0}};
    const struct agx_pfn_run far[1] = {{1ull << 30, 4}};
    const struct agx_pfn_run edge[1] = {{(1ull << 30) - 4, 4}}; /* the last 16 KiB below 2^42: fine */
    const struct agx_pfn_run over[1] = {{(1ull << 30) - 4, 8}};
    const struct agx_pfn_run wrap[1] = {{~0ull - 2, 8}};

    setup();
    CHECK_EQ(agx_gpuva_map(NULL, VA0, ok, 1, AGX_UAT_CLASS_NORMAL, &res), AGX_EINVAL);
    CHECK_EQ(res.why, AGX_GPUVA_E_ARG);
    CHECK_EQ(agx_gpuva_map(&cu, VA0, NULL, 1, AGX_UAT_CLASS_NORMAL, &res), AGX_EINVAL);
    CHECK_EQ(agx_gpuva_map(&cu, VA0, ok, 0, AGX_UAT_CLASS_NORMAL, &res), AGX_EINVAL);
    CHECK_EQ(agx_gpuva_map(&cu, VA0, ok, 1, AGX_UAT_CLASS_COUNT, &res), AGX_EINVAL);
    CHECK_EQ(res.why, AGX_GPUVA_E_ARG);
    CHECK_EQ(agx_gpuva_map(&cu, VA0 + 0x1000, ok, 1, AGX_UAT_CLASS_NORMAL, &res), AGX_EINVAL); /* a 4 KB aligned VA is not a leaf */
    CHECK_EQ(res.why, AGX_GPUVA_E_VA_ALIGN);
    CHECK_EQ(agx_gpuva_map(&cu, VA0, six, 1, AGX_UAT_CLASS_NORMAL, &res), AGX_EINVAL);
    CHECK_EQ(res.why, AGX_GPUVA_E_LEN);
    CHECK_EQ(agx_gpuva_map(&cu, VA0, empty, 1, AGX_UAT_CLASS_NORMAL, &res), AGX_EINVAL);
    CHECK_EQ(res.why, AGX_GPUVA_E_RUN);
    CHECK_EQ(agx_gpuva_map(&cu, VA0, wrap, 1, AGX_UAT_CLASS_NORMAL, &res), AGX_EINVAL);
    CHECK(res.why == AGX_GPUVA_E_RUN || res.why == AGX_GPUVA_E_PA_RANGE);
    CHECK_EQ(agx_gpuva_map(&cu, VA0, misal, 1, AGX_UAT_CLASS_NORMAL, &res), AGX_EINVAL); /* pa 0x101000: a 4 KB page that is not the start of a 16 KiB frame */
    CHECK_EQ(res.why, AGX_GPUVA_E_PFN_ALIGN);
    CHECK_EQ(res.leaf, 0u);
    CHECK_EQ(res.bad_va, VA0);
    CHECK_EQ(agx_gpuva_map(&cu, VA0, split, 2, AGX_UAT_CLASS_NORMAL, &res), AGX_EINVAL);
    CHECK_EQ(res.why, AGX_GPUVA_E_PFN_SPLIT);
    CHECK_EQ(agx_gpuva_map(&cu, VA0, split2, 3, AGX_UAT_CLASS_NORMAL, &res), AGX_EINVAL); /* leaf 0 is fine, leaf 1 is split: leaf 0 is NOT written either */
    CHECK_EQ(res.why, AGX_GPUVA_E_PFN_SPLIT);
    CHECK_EQ(res.leaf, 1u);
    CHECK_EQ(res.bad_va, VA0 + 0x4000);
    CHECK_EQ(leaf_pa(&cu, VA0), 0);
    CHECK_EQ(agx_gpuva_map(&cu, VA0, far, 1, AGX_UAT_CLASS_NORMAL, &res), AGX_EINVAL);
    CHECK_EQ(res.why, AGX_GPUVA_E_PA_RANGE);
    CHECK_EQ(agx_gpuva_map(&cu, VA0, over, 1, AGX_UAT_CLASS_NORMAL, &res), AGX_EINVAL);
    CHECK_EQ(res.why, AGX_GPUVA_E_PA_RANGE);
    CHECK_EQ(agx_gpuva_map(&cu, VA0, edge, 1, AGX_UAT_CLASS_NORMAL, &res), AGX_OK);
    CHECK_EQ(leaf_pa(&cu, VA0), 0x3ffffffc000ull);
    CHECK_EQ(agx_gpuva_unmap(&cu, VA0, 4, NULL), AGX_OK);
    /* the windows: bank 1, the end of the 43-bit space, the driver's range-6 windows and their +/- 2^36 aliases */
    CHECK_EQ(agx_gpuva_map(&cu, 1ull << 42, ok, 1, AGX_UAT_CLASS_NORMAL, &res), AGX_EINVAL);
    CHECK_EQ(res.why, AGX_GPUVA_E_BANK1);
    CHECK_EQ(agx_gpuva_map(&cu, (1ull << 42) - 0x4000, ok, 1, AGX_UAT_CLASS_NORMAL, &res), AGX_EINVAL); /* two leaves from the last one: crosses into bank 1 */
    CHECK_EQ(res.why, AGX_GPUVA_E_BANK1);
    CHECK_EQ(agx_gpuva_map(&cu, AGX_KSM_GPU_R6_BASE, ok, 1, AGX_UAT_CLASS_NORMAL, &res), AGX_EINVAL);
    CHECK_EQ(res.why, AGX_GPUVA_E_RESERVED);
    CHECK_EQ(agx_gpuva_map(&cu, AGX_KSM_GPU_R6_BASE + 0x20000000ull + 0x4000000ull, ok, 1, AGX_UAT_CLASS_NORMAL, &res), AGX_EINVAL); /* a render instance window */
    CHECK_EQ(res.why, AGX_GPUVA_E_RESERVED);
    CHECK_EQ(agx_gpuva_map(&cu, AGX_KSM_GPU_R6_BASE + 0x1000000000ull + 0x20000000ull, ok, 1, AGX_UAT_CLASS_NORMAL, &res), AGX_EINVAL); /* its +2^36 alias */
    CHECK_EQ(res.why, AGX_GPUVA_E_RESERVED);
    CHECK_EQ(agx_gpuva_map(&cu, AGX_KSM_GPU_R6_BASE - 0x1000000000ull + 0x20000000ull, ok, 1, AGX_UAT_CLASS_NORMAL, &res), AGX_EINVAL); /* its -2^36 alias */
    CHECK_EQ(res.why, AGX_GPUVA_E_RESERVED);
    CHECK_EQ(agx_gpuva_map(&cu, AGX_KSM_GPU_R6_BASE + 0x80000000ull, ok, 1, AGX_UAT_CLASS_NORMAL, &res), AGX_OK); /* just past the windows */
    CHECK_EQ(agx_gpuva_unmap(&cu, AGX_KSM_GPU_R6_BASE, 4, &res), AGX_EINVAL); /* a user unmap cannot reach them either */
    CHECK_EQ(res.why, AGX_GPUVA_E_RESERVED);
    CHECK_EQ(agx_gpuva_unmap(&cu, VA0 + 0x1000, 4, &res), AGX_EINVAL);
    CHECK_EQ(res.why, AGX_GPUVA_E_VA_ALIGN);
    CHECK_EQ(agx_gpuva_unmap(&cu, VA0, 6, &res), AGX_EINVAL);
    CHECK_EQ(res.why, AGX_GPUVA_E_LEN);
    (void)misal2;
    CHECK(strcmp(agx_gpuva_why_str(AGX_GPUVA_E_PFN_SPLIT), "leaf pages not physically consecutive") == 0);
}

TEST(a_grow_only_table_refuses_the_unmap) {
    struct agx_gpuva_res res;
    /* two physically separate leaves that straddle a 32 MiB boundary: the second leaf needs a new leaf table */
    const uint64_t va = 0x10000000ull + 0x2000000ull - 0x4000ull;
    const struct agx_pfn_run r[2] = {{0x100, 4}, {0x300, 4}};

    setup();
    CHECK_EQ(agx_gpuva_map(&cu, va, r, 2, AGX_UAT_CLASS_NORMAL, &res), AGX_OK);
    CHECK(res.leaves == 2 && res.stretches == 2);
    CHECK_EQ(agx_gpuva_unmap(&cu, va, 8, NULL), AGX_OK);
    cu.fw_live = true; /* the context-0 situation: grow-only */
    CHECK_EQ(agx_gpuva_map(&cu, va, r, 2, AGX_UAT_CLASS_NORMAL, &res), AGX_OK); /* mapping where nothing is mapped is allowed while live */
    CHECK_EQ(agx_gpuva_unmap(&cu, va, 8, &res), AGX_EUNRESOLVED);
    CHECK_EQ(leaf_pa(&cu, va), 0x100000ull); /* still mapped */
    cu.fw_live = false;
    CHECK_EQ(agx_gpuva_unmap(&cu, va, 8, NULL), AGX_OK);
}

static void *failing_alloc(agx_os *os, size_t bytes, size_t align, uint64_t *out_pa)
{
    (void)os;
    (void)bytes;
    (void)align;
    (void)out_pa;
    return NULL;
}

TEST(an_allocation_failure_in_the_second_stretch_rolls_the_first_back) {
    struct agx_gpuva_res res;
    const uint64_t va = 0x10000000ull + 0x2000000ull - 0x4000ull; /* leaf 0 in one leaf table, leaf 1 in the next */
    const struct agx_pfn_run r[2] = {{0x100, 4}, {0x300, 4}};
    const struct agx_pfn_run pre[1] = {{0x500, 4}};
    void *(*orig)(agx_os *, size_t, size_t, uint64_t *);

    setup();
    CHECK_EQ(agx_gpuva_map(&cu, va, pre, 1, AGX_UAT_CLASS_NORMAL, &res), AGX_OK); /* the table of leaf 0 exists; the one of leaf 1 does not */
    CHECK_EQ(agx_gpuva_unmap(&cu, va, 4, NULL), AGX_OK);
    orig = f.os.alloc_coherent;
    f.os.alloc_coherent = failing_alloc;
    CHECK_EQ(agx_gpuva_map(&cu, va, r, 2, AGX_UAT_CLASS_NORMAL, &res), AGX_ENOMEM);
    f.os.alloc_coherent = orig;
    CHECK(res.leaves == 0 && res.stretches == 0);
    CHECK_EQ(leaf_pa(&cu, va), 0); /* the first stretch was written and is gone again */
    CHECK_EQ(leaf_pa(&cu, va + 0x4000), 0);
}
