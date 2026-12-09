// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Contexts task (2026-11-24): the limit of render contexts, the slot leaks, the log disarm at the unmap, the leak per in-place reinstall.
 * Core parts run for real (windows, slot policy, the descriptor block of the parked slots: capture, adopt, no allocation at adopt); the Windows-only glue is checked by its text, as test_glue.c does. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "agx_test.h"
#include "fake_os.h"
#include "agx_gpu.h"
#include "agx_gpuva.h"
#include "agx_attach_rctx.h"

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

static const char *at(const char *s, const char *needle)
{
    return s != NULL ? strstr(s, needle) : NULL;
}

/* "a" occurs before "b" in s (both present) */
static _Bool before(const char *s, const char *a, const char *b)
{
    const char *pa = at(s, a), *pb = at(s, b);

    return pa != NULL && pb != NULL && pa < pb;
}

/* ---- 1. the limit: how many slots the layout holds ---- */

TEST(the_layout_holds_thirty_one_render_slots_each_with_its_own_window_context_queue_pair_and_hw_buffer_id) {
    const uint64_t far0 = AGX_KSM_UMAB_FAR_VA;
    const uint64_t far1 = far0 + (uint64_t)AGX_KSM_UMA_BLOCK_BYTES * AGX_KSM_UMA_BLOCKS + AGX_KSM_UMAL_LIST_BYTES + 0x100000; /* pool, page list, block list page and a MiB of slack */
    /* the end of the single instance under the driver's policy (it starts at AGX_RND_R6_BASE, no window cap): heap, RTM, OPB, queues and the alignments */
    const uint64_t single_end = AGX_RND_R6_BASE + agx_gpu_render_policy_heap_bytes(&(struct agx_gpu_render_policy){.heap_blocks = AGX_GPU_POLICY_HEAP_BLOCKS}) + (16ull << 20);

    CHECK_EQ(AGX_RND_S6_SLOTS, 31u);
    CHECK_EQ(AGX_GPU_RCTX_SLOTS, 31u);
    CHECK_EQ(AGX_GPU_UCTX_N, 31u);
    CHECK_EQ(AGX_DESC_MAX_RSLOT, 31u);
    for (unsigned k = 0; k < AGX_RND_S6_SLOTS; k++) {
        const uint64_t w = agx_rnd_s6_window(k), n = agx_rnd_s6_window_bytes(w);

        CHECK_EQ(n, k < AGX_RND_S6_MID_SLOTS ? AGX_RND_S6_STRIDE : AGX_RND_S6_STRIDE3);
        CHECK_EQ(w % n, 0u);
        CHECK(w >= single_end);                                       /* past the single instance and the ksm buffers */
        CHECK(w + n <= AGX_KSM_GPU_R6_BASE + 0x80000000ull);          /* inside the driver-owned 2 GiB of range 6 (agx_gpuva.c RESERVED_SPAN: no VA contract changes) */
        CHECK(w + n <= far0 || w >= far1);                            /* clear of the far UMA pool */
        CHECK(!agx_gpuva_range_ok(w, n, NULL));                       /* and a user mapping cannot land in it */
        for (unsigned j = 0; j < k; j++) {
            const uint64_t v = agx_rnd_s6_window(j);

            CHECK(v + agx_rnd_s6_window_bytes(v) <= w || w + n <= v);
        }
        CHECK(k + 1 < 64u);        /* the user-context record: iBoot's GPTBAT takes ctx 1..63 (AGX_UAT_NCTX_USER) */
        CHECK(3u + 2u * k + 1u < AGX_KSM_NQ); /* the queue pair inside the 128 kick queues */
        CHECK(1u + k < 32u);       /* the HW-buffer id below the width of the firmware's in-use mask (DAT_72d20 is read as a bit set; its width is INFERRED) */
    }
    CHECK_EQ(agx_rnd_s6_window(0), AGX_RND_S6_BASE); /* the first eight are where the two proven slots always were */
    CHECK_EQ(agx_rnd_s6_window(7), AGX_RND_S6_BASE + 7 * AGX_RND_S6_STRIDE);
    CHECK_EQ(agx_rnd_s6_window(19), AGX_RND_S6_BASE2 + 11 * AGX_RND_S6_STRIDE); /* the contexts-task windows did not move */
    CHECK_EQ(agx_rnd_s6_window(30) + AGX_RND_S6_STRIDE3, AGX_RND_S6_BASE);    /* the 32 MiB windows end where slot 0's begins */
}

/* a light slot's buffers fit its 32 MiB window with the alignments agx_rnd_alloc uses (64 KiB each, 512 KiB for the heap); a full slot fits 64 MiB */
static uint64_t slot_span(const struct agx_gpu_render_policy *pol)
{
    struct agx_rnd_cfg c = {0};
    uint64_t at = 0;

    agx_gpu_render_policy_apply_create(&c, pol);
    for (unsigned i = 0; i < AGX_RB_COUNT; i++) {
        at = (at + 0xffffull) & ~0xffffull;
        if (i == AGX_RB_PMB)
            at = (at + 0x7ffffull) & ~0x7ffffull;
        at += agx_rnd_buf_bytes(&c, i);
    }
    return at;
}

TEST(a_light_slot_costs_under_fifteen_mib_and_fits_a_32_mib_window_a_full_slot_fits_64_mib) {
    const struct agx_gpu_render_policy drv = agx_gpu_render_policy_driver();
    const struct agx_gpu_render_policy l = agx_gpu_rctx_slot_policy(&drv, 1), f = agx_gpu_rctx_slot_policy(&drv, 0);

    CHECK(slot_span(&l) < (15ull << 20));
    CHECK(slot_span(&l) <= AGX_RND_S6_STRIDE3);
    CHECK(slot_span(&f) <= AGX_RND_S6_STRIDE);
    CHECK(slot_span(&f) > AGX_RND_S6_STRIDE3); /* so a full slot must never get a 32 MiB window: only slot 0 is full */
    CHECK(AGX_GPU_RCTX_FULL_SLOTS <= AGX_RND_S6_MID_SLOTS);
}

TEST(a_slot_from_the_fifth_on_gets_a_light_heap_and_the_pool_says_how_much_the_next_create_takes) {
    const struct agx_gpu_render_policy drv = agx_gpu_render_policy_driver();
    static struct agx_gpu_rctx_pool p;
    struct agx_gpu_render_policy l = agx_gpu_rctx_slot_policy(&drv, AGX_GPU_RCTX_FULL_SLOTS);
    const uint64_t full = agx_gpu_render_policy_heap_bytes(&drv), light = agx_gpu_render_policy_heap_bytes(&l);

    for (unsigned k = 0; k < AGX_GPU_RCTX_FULL_SLOTS; k++) {
        const struct agx_gpu_render_policy f = agx_gpu_rctx_slot_policy(&drv, k);

        CHECK_EQ(f.heap_blocks, drv.heap_blocks);
        CHECK_EQ(f.listed_blocks, drv.listed_blocks);
    }
    CHECK_EQ(full, 48ull << 20);
    CHECK_EQ(light, 8ull << 20);   /* pool-001: 16 blocks, 4 listed (2 MiB, the macOS starting parameter buffer) + 12 growth */
    CHECK_EQ(l.listed_blocks, 4u);
    CHECK(l.grow == drv.grow && l.ta_pmflag == drv.ta_pmflag && l.listed_blocks < l.heap_blocks);
    CHECK_EQ(agx_gpu_rctx_slot_policy(&drv, 19).heap_blocks, AGX_GPU_POLICY_LIGHT_HEAP_BLOCKS);
    /* a hand policy that is already smaller is not made bigger */
    {
        struct agx_gpu_render_policy tiny = {.heap_blocks = 8, .listed_blocks = 4, .grow = 1, .ta_pmflag = 1};

        CHECK_EQ(agx_gpu_rctx_slot_policy(&tiny, 10).heap_blocks, 8u);
    }
    /* the heap the next acquire would take from the pool: full below the split, light above, 0 for a parked slot, "none" at the limit */
    agx_gpu_rctx_pool_init(&p);
    CHECK_EQ(agx_gpu_rctx_pool_set_limit(&p, 6), 6u);
    CHECK_EQ(agx_gpu_rctx_pool_next_heap_bytes(&p, &drv), full);
    for (unsigned k = 0; k < 4; k++)
        p.state[k] = AGX_RSLOT_LIVE;
    CHECK_EQ(agx_gpu_rctx_pool_next_heap_bytes(&p, &drv), light); /* slot 4 */
    p.state[4] = AGX_RSLOT_DYING;                                  /* a dying slot is neither free nor reusable */
    CHECK_EQ(agx_gpu_rctx_pool_next_heap_bytes(&p, &drv), light); /* slot 5 */
    {
        static struct agx_gpu_rctx_pool q;

        agx_gpu_rctx_pool_init(&q);
        (void)agx_gpu_rctx_pool_set_limit(&q, 6);
        q.state[0] = AGX_RSLOT_LIVE;
        CHECK_EQ(agx_gpu_rctx_pool_next_heap_bytes(&q, &drv), light); /* pool-001: slot 1 is already light */
    }
    p.state[5] = AGX_RSLOT_LIVE;
    CHECK_EQ(agx_gpu_rctx_pool_next_heap_bytes(&p, &drv), UINT64_MAX);
    p.state[2] = AGX_RSLOT_PARKED;
    CHECK_EQ(agx_gpu_rctx_pool_next_heap_bytes(&p, &drv), 0u);
    CHECK_EQ(agx_gpu_rctx_pool_live(&p), 4u);
    CHECK_EQ(agx_gpu_rctx_pool_dying(&p), 1u);
}

/* ---- 2. the descriptor block of the parked slots: one block for the whole chain of instances, no pool page made at adopt ---- */

#define BP_PA 0x0000010000000000ull /* 16 KiB aligned, inside the 42-bit field of a table entry */
#define BP_BYTES (16u << 20)
static struct {
    uint8_t *va;
    size_t used, high;
    unsigned allocs, leaked;
    int on;
} bp;

static void *bp_alloc(agx_os *os, size_t bytes, size_t align, uint64_t *out_pa)
{
    size_t at;

    (void)os;
    if (!bp.on || bytes == 0)
        return NULL;
    if (align == 0)
        align = 1;
    at = (bp.used + align - 1) & ~(align - 1);
    if (at > BP_BYTES || bytes > BP_BYTES - at)
        return NULL;
    bp.used = at + bytes;
    if (bp.used > bp.high)
        bp.high = bp.used;
    bp.allocs++;
    memset(bp.va + at, 0, bytes);
    *out_pa = BP_PA + at;
    return bp.va + at;
}

static void bp_free(agx_os *os, void *va, size_t bytes)
{
    const uint8_t *p = va;

    (void)os;
    if (p != NULL && p >= bp.va && (size_t)(p - bp.va) + bytes == bp.used)
        bp.used = (size_t)(p - bp.va);
    else if (p != NULL)
        bp.leaked++;
}

/* agx_os_wdm_adopt_coherent, the same test */
static void *bp_adopt(agx_os *os, uint64_t pa, size_t bytes)
{
    (void)os;
    if (!bp.on || pa < BP_PA || pa - BP_PA > bp.used || bytes > bp.used - (size_t)(pa - BP_PA))
        return NULL;
    return bp.va + (size_t)(pa - BP_PA);
}

static uint64_t bp_cpa(agx_os *os, const void *va)
{
    const uint8_t *p = va;

    (void)os;
    if (!bp.on || p < bp.va || (size_t)(p - bp.va) >= bp.used)
        return 0;
    return BP_PA + (uint64_t)(p - bp.va);
}

/* agx_os_wdm_pool_enable: the next instance's pool resumes at the end the descriptor records */
static void bp_enable(size_t used, size_t high)
{
    bp.used = high > used ? high : used;
    bp.high = bp.used;
    bp.on = 1;
}

static fake_os f;

static void *t_adopt(agx_os *os, uint64_t pa, size_t bytes)
{
    return fake_os_pa_to_va((fake_os *)os, pa, bytes);
}

static uint64_t t_cpa(agx_os *os, const void *va)
{
    fake_os *ff = (fake_os *)os;

    for (unsigned i = 0; i < ff->nblocks; i++)
        if ((const uint8_t *)va >= (const uint8_t *)ff->blocks[i].va && (const uint8_t *)va < (const uint8_t *)ff->blocks[i].va + ff->blocks[i].bytes)
            return ff->blocks[i].pa + (uint64_t)((const uint8_t *)va - (const uint8_t *)ff->blocks[i].va);
    return 0;
}

/* a line among the logged ones (the adopt ends with its census line, so the line a test wants is not always the last) */
static _Bool logged(const char *want)
{
    for (unsigned i = 0; i < f.nlog && i < 64; i++)
        if (strstr(f.log_hist[i], want) != NULL)
            return 1;
    return strstr(f.last_log, want) != NULL;
}

static void *page(uint64_t *pa)
{
    return agx_alloc_coherent(&f.os, AGX_UAT_PAGE, AGX_UAT_PAGE, pa);
}

static struct agx_gpu g1, g2;
static struct agx_gpu_rctx_pool p1, p2;

/* a parked slot k of g1 with a root, one PDE table, two leaf tables and the mirror page of the PDE table; every page from the fake allocator */
static void make_parked_slot(unsigned k, uint64_t **mirror_out)
{
    uint64_t pa, root_pa, pde_pa, kq_pa, leaf_pa[2];
    uint64_t *root = page(&root_pa), *pde = page(&pde_pa), **mir = page(&pa);
    struct agx_gpu_rctx *rc = &p1.rc[k];
    struct agx_ksm_uctx *u = &g1.uctx[k];
    const unsigned top = 3;

    for (unsigned i = 0; i < 2; i++) {
        mir[i] = page(&leaf_pa[i]);
        pde[i] = (leaf_pa[i] & AGX_UAT_PA_MASK) | 1;
    }
    root[top] = (pde_pa & AGX_UAT_PA_MASK) | 1;
    memset(u, 0, sizeof *u);
    u->parked = 1;
    u->mirror = 1;
    u->uat.root_pa[0] = root_pa;
    u->uat.root[0] = root;
    u->uat.pde[0][top] = pde;
    u->uat.leaf[0][top] = (uint64_t **)mir;
    memset(rc, 0, sizeof *rc);
    rc->slot = k;
    rc->ctx = k + 1;
    rc->hwbuf = k + 1;
    rc->owners = 3;
    rc->parked = 1;
    rc->rnd.allocated = 1;
    rc->rnd.win6 = agx_rnd_s6_window(k);
    for (unsigned q = 0; q < 2; q++) { /* the two kick queues: the adopt reads their timestamps */
        const unsigned i = q ? AGX_RB_KQ_3D : AGX_RB_KQ_TA;
        void *v = agx_alloc_coherent(&f.os, 0x20000, AGX_UAT_PAGE, &kq_pa);

        rc->rnd.b[i] = (struct agx_ksm_buf){.va = v, .pa = kq_pa, .fwva = 0xfffffc0000100000ull + i, .gpu = rc->rnd.win6 + 0x10000u * i, .bytes = 0x20000};
    }
    p1.state[k] = AGX_RSLOT_PARKED;
    *mirror_out = (uint64_t *)mir;
}

static void bp_setup(void);
static unsigned cap(struct agx_desc *d, struct agx_gpu *g, struct agx_gpu_rctx_pool *p, uint64_t *xpa);

/* every test of the block runs on the pool as the driver runs it (2b below) */
static void setup_gpus(void)
{
    bp_setup();
}

TEST(the_parked_slots_go_into_one_pool_block_that_a_second_capture_reuses_and_an_empty_pool_does_not_make) {
    struct agx_desc d;
    uint64_t xpa = 0, *mir0;
    unsigned live0;

    setup_gpus();
    memset(&d, 0, sizeof d);
    CHECK_EQ(cap(&d, &g1, &p1, &xpa), 0u); /* nothing parked, no block made: nothing allocated */
    CHECK_EQ(xpa, 0u);
    CHECK_EQ(d.rslot_pa, 0u);
    make_parked_slot(0, &mir0);
    make_parked_slot(1, &mir0);
    live0 = bp.allocs;
    CHECK_EQ(cap(&d, &g1, &p1, &xpa), 2u);
    CHECK(xpa != 0 && d.rslot_pa == xpa && d.rslot_n == 2u && d.rslot_bytes == sizeof(struct agx_desc_rslots) && d.rslot_crc != 0);
    CHECK_EQ(bp.allocs, live0 + 1); /* the one block */
    {
        const uint64_t again = xpa;
        struct agx_desc d2;

        memset(&d2, 0, sizeof d2);
        CHECK_EQ(cap(&d2, &g1, &p1, &xpa), 2u); /* the detach after the next instance: the same block */
        CHECK_EQ(xpa, again);
        CHECK_EQ(bp.allocs, live0 + 1);
        CHECK_MEM(&d, &d2, sizeof d); /* byte for byte: the start's re-capture compares the sealed descriptors */
    }
    /* a LIVE slot is not carried, the log says why */
    p1.state[1] = AGX_RSLOT_LIVE;
    memset(&d, 0, sizeof d);
    CHECK_EQ(cap(&d, &g1, &p1, &xpa), 1u);
    CHECK(strstr(f.log_hist[0], "render slot") != NULL || f.nlog != 0);
}

TEST(adopting_the_block_rebuilds_the_slots_and_takes_the_mirror_pages_of_the_descriptor_instead_of_making_new_ones) {
    struct agx_desc d;
    uint64_t xpa = 0, *mir0 = NULL, *mir1 = NULL;
    unsigned live0;
    uint8_t *blk;

    setup_gpus();
    memset(&d, 0, sizeof d);
    make_parked_slot(0, &mir0);
    make_parked_slot(1, &mir1);
    CHECK_EQ(cap(&d, &g1, &p1, &xpa), 2u);
    live0 = bp.allocs;
    CHECK_EQ(agx_attach_adopt_rctx(&d, &g2, &p2, NULL), AGX_OK);
    CHECK_EQ(bp.allocs, live0); /* the leak: this used to allocate 16 KiB per root entry per parked slot, at every attach, from a pool that never gives memory back */
    CHECK(p2.state[0] == AGX_RSLOT_PARKED && p2.state[1] == AGX_RSLOT_PARKED && p2.state[2] == AGX_RSLOT_FREE);
    CHECK(p2.rc[0].ctx == 1 && p2.rc[1].ctx == 2 && p2.rc[1].slot == 1 && p2.rc[1].hwbuf == 2 && p2.rc[0].owners == 3 && p2.rc[0].parked && !p2.rc[0].ready);
    CHECK(p2.rc[0].rnd.win6 == agx_rnd_s6_window(0) && p2.rc[1].rnd.win6 == agx_rnd_s6_window(1));
    CHECK(g2.uctx[0].parked && g2.uctx[1].parked && !g2.uctx[0].ready);
    CHECK(g2.uctx[1].uat.leaf[0][3] == (uint64_t **)mir1 && g2.uctx[0].uat.leaf[0][3] != (uint64_t **)mir1); /* the page of ITS slot */
    CHECK(g2.uctx[0].uat.leaf[0][3][0] != NULL && g2.uctx[0].uat.leaf[0][3][1] != NULL && g2.uctx[0].uat.leaf[0][3][2] == NULL); /* the entries are rebuilt from the PDE table */
    /* the adopted pool captures again to the very same bytes: the start compares the descriptors */
    {
        struct agx_desc d3;
        uint64_t x3 = xpa;

        memset(&d3, 0, sizeof d3);
        CHECK_EQ(cap(&d3, &g2, &p2, &x3), 2u);
        CHECK_EQ(x3, xpa);
        CHECK_EQ(d3.rslot_crc, d.rslot_crc);
    }
    /* a damaged block is refused whole, nothing adopted */
    blk = bp_adopt(&f.os, xpa, sizeof(struct agx_desc_rslots));
    CHECK(blk != NULL);
    blk[100] ^= 0x40;
    memset(&p2, 0, sizeof p2);
    agx_gpu_rctx_pool_init(&p2);
    {
        unsigned dropped = 0;

        CHECK_EQ(agx_attach_adopt_rctx(&d, &g2, &p2, &dropped), AGX_EINVAL);
        CHECK_EQ(dropped, 2u);
        CHECK(strstr(f.last_log, "damaged") != NULL && strstr(f.last_log, "2 parked slot(s) dropped, none adopted") != NULL);
    }
    CHECK_EQ(p2.state[0], (unsigned)AGX_RSLOT_FREE);
    blk[100] ^= 0x40;
    /* no block in the descriptor: nothing to do */
    d.rslot_pa = 0;
    d.rslot_n = 0;
    CHECK_EQ(agx_attach_adopt_rctx(&d, &g2, &p2, NULL), AGX_OK);
}

TEST(the_layout_id_changes_with_the_slot_count_so_an_older_descriptor_is_refused_not_misread) {
    CHECK(sizeof(struct agx_desc) <= 16384);                /* the descriptor page of the reserved range */
    CHECK(sizeof(struct agx_desc_rslots) > 16384);          /* which is why the slots live in a block of the pool */
    CHECK(agx_attach_layout_id() != 0);
}

/* ---- 2b. the reserved pool as agx_os_wdm runs it: a bump allocator, adopt only inside [pool_pa, pool_pa + used) (hardware 2026-11-24, M2-PREP 41: "ATTACH adopted 1 parked render
 * context(s) from the descriptor: status 5", Code 43 at every retry). The fake allocator above hands out PAs anywhere, so it could not see a page that lies past the pool end the descriptor records. ---- */

/* a fresh boot of the pool (keeps the memory: the reserved range survives the driver) */
static void bp_setup(void)
{
    uint64_t pa;

    if (bp.va == NULL)
        bp.va = aligned_alloc(AGX_UAT_PAGE, BP_BYTES);
    memset(bp.va, 0xa5, BP_BYTES);
    bp.used = bp.high = 0;
    bp.allocs = bp.leaked = 0;
    bp.on = 1;
    fake_os_init(&f);
    f.os.alloc_coherent = bp_alloc;
    f.os.free_coherent = bp_free;
    f.os.adopt_coherent = bp_adopt;
    f.os.coherent_pa = bp_cpa;
    memset(&g1, 0, sizeof g1);
    memset(&g2, 0, sizeof g2);
    g1.dev.os = g2.dev.os = &f.os;
    g1.dev.uat = &g1.uat;
    g2.dev.uat = &g2.uat;
    g1.ksm.b[AGX_KSM_B_OUT].bytes = g2.ksm.b[AGX_KSM_B_OUT].bytes = 0x4000;
    g1.uat.root[1] = g2.uat.root[1] = page(&pa); /* context 0's bank 1 (adopted by agx_attach_adopt before the slots) */
    g1.uat.root_pa[1] = g2.uat.root_pa[1] = pa;
    agx_gpu_rctx_pool_init(&p1);
    agx_gpu_rctx_pool_init(&p2);
}

/* the descriptor's pool fields, as life_att_ctx reads them from the pool and agx_desc_capture copies them */
static void desc_pool(struct agx_desc *d)
{
    d->pool_pa = BP_PA;
    d->pool_bytes = BP_BYTES;
    d->pool_used = bp.used;
    d->pool_high = bp.high;
    d->pool_allocs = bp.allocs;
}

/* the stop, in the order agx_life_detach runs it: the slot block is made, THEN the pool fields are read, then the slots are written into the block */
static unsigned cap(struct agx_desc *d, struct agx_gpu *g, struct agx_gpu_rctx_pool *p, uint64_t *xpa)
{
    memset(d, 0, sizeof *d);
    if (agx_desc_rctx_reserve(g, p, xpa) != AGX_OK)
        return 0;
    desc_pool(d);
    return agx_desc_capture_rctx(d, g, p, xpa);
}

static unsigned stop_device(struct agx_desc *d, uint64_t *xpa)
{
    return cap(d, &g1, &p1, xpa);
}

/* the start of the next instance, as agx_life_attach: the pool resumes at agx_desc_pool_resume, then the slots are adopted */
static agx_status start_device(const struct agx_desc *d)
{
    bp_enable((size_t)agx_desc_pool_resume(d), (size_t)d->pool_high);
    return agx_attach_adopt_rctx(d, &g2, &p2, NULL);
}

TEST(a_parked_context_of_a_process_survives_the_first_in_place_replace_of_a_boot_with_the_pool_as_the_driver_runs_it) {
    struct agx_desc d;
    uint64_t xpa = 0, *mir = NULL;

    bp_setup();
    make_parked_slot(0, &mir); /* ShellHost's context, parked by park_all at the stop */
    CHECK_EQ(stop_device(&d, &xpa), 1u);
    CHECK(xpa != 0 && d.rslot_pa == xpa);
    /* the slot block and every page the slot names must be inside the pool end the descriptor records: the next instance adopts nothing past it, and its allocator overwrites what lies there */
    CHECK(d.rslot_pa >= d.pool_pa && d.rslot_pa + d.rslot_bytes <= d.pool_pa + d.pool_used);
    CHECK_EQ(start_device(&d), AGX_OK);
    CHECK_EQ(p2.state[0], (unsigned)AGX_RSLOT_PARKED);
    CHECK(g2.uctx[0].parked && g2.uctx[0].uat.leaf[0][3] == (uint64_t **)mir);
    /* and a second replace: the next stop reuses the block */
    {
        struct agx_desc d2;
        uint64_t x2 = d.rslot_pa;

        memcpy(&g1, &g2, sizeof g1);
        memcpy(&p1, &p2, sizeof p1);
        CHECK_EQ(stop_device(&d2, &x2), 1u);
        CHECK_EQ(x2, d.rslot_pa);
        agx_gpu_rctx_pool_init(&p2);
        memset(&g2.uctx, 0, sizeof g2.uctx);
        CHECK_EQ(start_device(&d2), AGX_OK);
        CHECK_EQ(p2.state[0], (unsigned)AGX_RSLOT_PARKED);
    }
}

TEST(a_descriptor_of_the_int002_driver_with_the_block_past_the_pool_end_is_adopted_and_the_old_order_is_caught_at_the_stop) {
    struct agx_desc d;
    uint64_t xpa = 0, *mir = NULL, sealed_used, sealed_high;
    size_t used_after;

    bp_setup();
    make_parked_slot(0, &mir);
    /* the int-002 stop: the pool fields read first, the block made after them (in agx_desc_capture_rctx) */
    memset(&d, 0, sizeof d);
    desc_pool(&d);
    sealed_used = d.pool_used;
    sealed_high = d.pool_high;
    CHECK_EQ(agx_desc_rctx_reserve(&g1, &p1, &xpa), AGX_OK);
    CHECK(xpa >= BP_PA + sealed_used); /* past the end the descriptor records */
    /* this driver refuses that order at the capture, naming the block and the range */
    CHECK_EQ(agx_desc_capture_rctx(&d, &g1, &p1, &xpa), 0u);
    CHECK(strstr(f.last_log, "outside the descriptor's pool") != NULL && strstr(f.last_log, "1 parked slot(s) are not carried over") != NULL);
    CHECK_EQ(d.rslot_pa, 0u);
    /* what int-002 wrote: the slots captured into the block, the descriptor's pool fields from before the block */
    desc_pool(&d);
    CHECK_EQ(agx_desc_capture_rctx(&d, &g1, &p1, &xpa), 1u);
    used_after = bp.used;
    d.pool_used = sealed_used;
    d.pool_high = sealed_high;
    /* the start resumes the pool above the block: the block is not overwritten, the slot is adopted */
    CHECK_EQ(agx_desc_pool_resume(&d), (uint64_t)used_after);
    CHECK_EQ(start_device(&d), AGX_OK);
    CHECK_EQ(p2.state[0], (unsigned)AGX_RSLOT_PARKED);
    CHECK(g2.uctx[0].parked && g2.uctx[0].uat.leaf[0][3] == (uint64_t **)mir);
    {
        uint64_t pa = 0;

        CHECK(agx_alloc_coherent(&f.os, 0x4000, AGX_UAT_PAGE, &pa) != NULL && pa >= xpa + sizeof(struct agx_desc_rslots)); /* the next allocation lands above the block */
    }
    /* without the block past the end the resume point is the recorded one */
    d.rslot_pa = 0;
    CHECK_EQ(agx_desc_pool_resume(&d), sealed_high > sealed_used ? sealed_high : sealed_used);
    /* a block outside the pool range altogether is not resumed over */
    d.rslot_pa = BP_PA + BP_BYTES;
    CHECK_EQ(agx_desc_pool_resume(&d), sealed_high > sealed_used ? sealed_high : sealed_used);
}

TEST(a_parked_slot_that_cannot_be_adopted_is_dropped_and_quarantined_the_others_are_adopted_and_the_log_names_the_pa_and_the_pool_range) {
    struct agx_desc d;
    uint64_t xpa = 0, *mir0 = NULL, *mir1 = NULL;
    unsigned dropped = 9;
    uint64_t *pde0, keep;
    char want[200];

    bp_setup();
    make_parked_slot(0, &mir0);
    make_parked_slot(1, &mir1);
    CHECK_EQ(stop_device(&d, &xpa), 2u);
    /* slot 0's PDE table names a leaf past the pool end (a page the next instance cannot reach) */
    pde0 = g1.uctx[0].uat.pde[0][3];
    keep = pde0[1];
    pde0[1] = ((BP_PA + BP_BYTES) & AGX_UAT_PA_MASK) | 1;
    bp_enable((size_t)agx_desc_pool_resume(&d), (size_t)d.pool_high);
    CHECK_EQ(agx_attach_adopt_rctx(&d, &g2, &p2, &dropped), AGX_EUNRESOLVED);
    CHECK_EQ(dropped, 1u);
    CHECK_EQ(p2.state[0], (unsigned)AGX_RSLOT_BROKEN); /* quarantined: its firmware channels are registered, it is not handed out */
    CHECK_EQ(p2.state[1], (unsigned)AGX_RSLOT_PARKED);
    CHECK(p2.rc[0].ctx == 0 && !p2.rc[0].parked && !p2.rc[0].rnd.allocated && p2.rc[0].rnd.guat == NULL);
    CHECK(!g2.uctx[0].parked && g2.uctx[0].uat.root[0] == NULL && g2.uctx[0].uat.leaf[0][3] == NULL);
    CHECK(g2.uctx[1].parked && g2.uctx[1].uat.leaf[0][3] == (uint64_t **)mir1);
    snprintf(want, sizeof want, "render slot 0 (context 1) dropped, status 5: its user leaf table at pa 0x%llx +0x4000 is not in the pool [0x%llx, 0x%llx)", (unsigned long long)(BP_PA + BP_BYTES),
             (unsigned long long)BP_PA, (unsigned long long)(BP_PA + (d.pool_high > d.pool_used ? d.pool_high : d.pool_used)));
    CHECK(logged(want));
    /* the acquire never hands out the quarantined slot; the next stop does not carry it (logged), the adopted one it does */
    {
        struct agx_desc d2;
        uint64_t x2 = xpa;

        memcpy(&g1, &g2, sizeof g1);
        memcpy(&p1, &p2, sizeof p1);
        CHECK_EQ(stop_device(&d2, &x2), 1u);
    }
    pde0[1] = keep;
    /* a block the pool does not reach drops every slot, the start goes on with all slots FREE */
    agx_gpu_rctx_pool_init(&p2);
    d.rslot_pa = BP_PA + BP_BYTES;
    CHECK_EQ(agx_attach_adopt_rctx(&d, &g2, &p2, &dropped), AGX_EUNRESOLVED);
    CHECK_EQ(dropped, 2u);
    CHECK(p2.state[0] == AGX_RSLOT_FREE && p2.state[1] == AGX_RSLOT_FREE);
    CHECK(strstr(f.last_log, "is outside the pool [0x") != NULL && strstr(f.last_log, "2 parked slot(s) dropped, none adopted") != NULL);
    /* and the next stop of that instance does not reuse the unreachable block address: it makes a new block inside the pool */
    {
        uint64_t x2 = d.rslot_pa;
        struct agx_desc d2;

        CHECK_EQ(cap(&d2, &g1, &p1, &x2), 1u);
        CHECK(x2 != d.rslot_pa && x2 >= BP_PA && x2 < BP_PA + bp.used);
    }
}

/* SLOTPARK (P9HANG round 24): the pool-overflow blocks of the WDDM glue (Windows RAM outside the reserved range, kept for the boot) */
#define MM_PA 0x0000020000000000ull
#define MM_BYTES (4u << 20)
static struct {
    uint8_t *va;
    size_t used;
} mm;

static void *mm_alloc(size_t bytes, uint64_t *pa)
{
    void *v;

    if (mm.va == NULL)
        mm.va = aligned_alloc(AGX_UAT_PAGE, MM_BYTES);
    if (mm.used + bytes > MM_BYTES)
        return NULL;
    v = mm.va + mm.used;
    *pa = MM_PA + mm.used;
    mm.used += (bytes + AGX_UAT_PAGE - 1) & ~(size_t)(AGX_UAT_PAGE - 1);
    return v;
}

/* agx_os_wdm_adopt_kept: a mapped kept block, never the reserved range */
static void *mm_kept(agx_os *os, uint64_t pa, size_t bytes)
{
    (void)os;
    if (mm.va == NULL || pa < MM_PA || pa - MM_PA > mm.used || bytes > mm.used - (size_t)(pa - MM_PA))
        return NULL;
    return mm.va + (size_t)(pa - MM_PA);
}

static struct agx_uat c0; /* context 0: one firmware, both instances */

/* slot k of g1 as make_parked_slot, with its two kick queues in overflow blocks mapped in context 0 at their firmware VAs (as agx_rnd_alloc maps every render buffer) */
static void make_overflow_slot(unsigned k)
{
    uint64_t *mir;

    make_parked_slot(k, &mir);
    for (unsigned q = 0; q < 2; q++) {
        const unsigned i = q ? AGX_RB_KQ_3D : AGX_RB_KQ_TA;
        struct agx_ksm_buf *b = &p1.rc[k].rnd.b[i];

        b->va = mm_alloc(b->bytes, &b->pa);
        b->fwva = 0x0000010000000000ull + 0x1000000ull * k + 0x100000ull * i;
        CHECK_EQ(agx_uat_map(&c0, b->fwva, b->pa, b->bytes, AGX_UAT_CLASS_FWBUF_RW), AGX_OK);
    }
}

TEST(a_slot_whose_buffers_overflowed_the_pool_is_carried_and_adopted_through_the_kept_blocks_only_where_context_0_maps_them) {
    struct agx_desc d;
    uint64_t xpa = 0, *mir = NULL;
    unsigned dropped = 9;

    bp_setup();
    mm.used = 0;
    memset(&c0, 0, sizeof c0);
    CHECK_EQ(agx_uat_init(&c0, &f.os), AGX_OK);
    g1.mm.uat = g2.mm.uat = &c0;
    make_parked_slot(0, &mir); /* slots 0..2 in the pool, slot 3 on: overflow (agx-int-169 / 171: "live contexts 4 ... overflow 3 block(s)") */
    make_overflow_slot(3);
    make_overflow_slot(4);
    /* an OS layer without adopt_kept: the stop does not carry them (the 169 / 171 behaviour), and says why */
    f.os.adopt_kept = NULL;
    CHECK_EQ(stop_device(&d, &xpa), 1u);
    CHECK(logged("render slot 3: its render buffer at pa 0x20000000000 is outside the descriptor's pool"));
    /* with it: every parked slot is carried */
    f.os.adopt_kept = mm_kept;
    CHECK_EQ(stop_device(&d, &xpa), 3u);
    /* slot 4's TA queue: context 0 now maps its firmware VA to another page (a stale record): only that slot is dropped, never viewed */
    {
        struct agx_ksm_buf *b = &p1.rc[4].rnd.b[AGX_RB_KQ_TA];
        uint64_t other;

        CHECK(mm_alloc(AGX_UAT_PAGE, &other) != NULL);
        CHECK_EQ(agx_uat_map_replace(&c0, b->fwva + AGX_UAT_PAGE, other, AGX_UAT_PAGE, AGX_UAT_CLASS_FWBUF_RW), AGX_OK);
    }
    f.nlog = 0;
    bp_enable((size_t)agx_desc_pool_resume(&d), (size_t)d.pool_high);
    CHECK_EQ(agx_attach_adopt_rctx(&d, &g2, &p2, &dropped), AGX_EUNRESOLVED);
    CHECK_EQ(dropped, 1u);
    CHECK_EQ(p2.state[0], (unsigned)AGX_RSLOT_PARKED);
    CHECK_EQ(p2.state[3], (unsigned)AGX_RSLOT_PARKED);
    CHECK(p2.rc[3].rnd.b[AGX_RB_KQ_TA].va == p1.rc[3].rnd.b[AGX_RB_KQ_TA].va && p2.rc[3].rnd.b[AGX_RB_KQ_3D].va == p1.rc[3].rnd.b[AGX_RB_KQ_3D].va);
    CHECK(p2.rc[3].rnd.queues && p2.rc[3].parked); /* reused as it is: the firmware keeps the one registration of its queue pair */
    CHECK_EQ(p2.state[4], (unsigned)AGX_RSLOT_BROKEN);
    CHECK(logged("render slot 4 (context 5) dropped, status 5: its render buffer at pa 0x2000"));
    CHECK(logged("render slots: 2 adopted (1 of them through kept blocks outside the pool), 1 dropped"));
    /* the next stop carries the adopted overflow slot again, from the views the adopt made */
    {
        struct agx_desc d2;
        uint64_t x2 = xpa;

        memcpy(&g1, &g2, sizeof g1);
        memcpy(&p1, &p2, sizeof p1);
        CHECK_EQ(stop_device(&d2, &x2), 2u);
    }
    f.os.adopt_kept = NULL;
}

TEST(glue_makes_the_slot_block_before_the_descriptor_reads_the_pool_and_never_fails_the_start_on_a_parked_slot) {
    char *life = slurp("../../win/gpu/agxkmd/wddm/agx_life.c");
    const char *det = at(life, "_Bool agx_life_detach(");
    const char *att = at(life, "agx_status agx_life_attach(");

    CHECK(life && det && att);
    /* M2-PREP 41: the block was made in agx_desc_capture_rctx, after life_att_ctx had read w->pool_used */
    CHECK(before(det, "agx_desc_rctx_reserve(g, l->rpool, &l->rslot_pa)", "life_att_ctx(g, w, rg, &c);\n    RtlZeroMemory(desc, sizeof *desc);"));
    CHECK(before(det, "life_att_ctx(g, w, rg, &c);\n    RtlZeroMemory(desc, sizeof *desc);", "agx_desc_capture_rctx(desc, g, l->rpool, &l->rslot_pa)"));
    /* the pool resumes above a block an older driver left past the end */
    CHECK(before(att, "agx_desc_pool_resume(desc)", "agx_os_wdm_pool_enable(w, (size_t)resume,"));
    CHECK(at(att, "agx_os_wdm_pool_enable(w, (size_t)desc->pool_used") == NULL);
    /* a failed adopt of a parked slot is logged, the start continues */
    {
        const char *ad = at(att, "st = agx_attach_adopt_rctx(desc, g, l->rpool, &dropped);");
        const char *nx = at(att, "g->bu.reached = AGX_BS_READY;");

        CHECK(ad && nx && ad < nx);
        CHECK(before(ad, "\n        st = AGX_OK;\n", "g->bu.reached = AGX_BS_READY;"));
        {
            const char *ret = strstr(ad, "return st;");

            CHECK(ret == NULL || ret > nx);
        }
    }
    free(life);
}

/* ---- 3. the Windows glue, by its text ---- */

TEST(glue_shares_one_slot_among_the_contexts_of_a_process_and_releases_it_with_the_last_one) {
    char *src = slurp("../../win/gpu/agxkmd/wddm/agx_wddm.c");
    const char *slot = at(src, "static NTSTATUS agx_wddm_ctx_slot(");
    const char *cc = at(src, "static NTSTATUS AgxDdiCreateContext(");
    const char *dc = at(src, "static NTSTATUS AgxDdiDestroyContext(");
    const char *dd = at(src, "static NTSTATUS AgxDdiDestroyDevice(");
    const char *dp = at(src, "static NTSTATUS AgxDdiDestroyProcess(");

    CHECK(src && slot && cc && dc && dd && dp);
    /* one slot per process: the second context takes the process's, counted; the pool is asked only when the process has none */
    CHECK(before(slot, "if (p->rc != NULL) {", "agx_gpu_rctx_pool_acquire("));
    CHECK(at(slot, "c->rc = p->rc;\n            p->nctx++;\n            c->counted = 1;") != NULL);
    CHECK(at(slot, "two contexts of the process raced") != NULL);
    CHECK(before(cc, "agx_m2_ctx_priv_check(", "agx_wddm_ctx_slot(a, c)"));
    /* the pool's memory is looked at before a new slot is made (a failed first create would leave a BROKEN slot and a half-made heap in a pool that never gives memory back) */
    CHECK(before(slot, "agx_gpu_rctx_pool_next_heap_bytes(", "agx_gpu_rctx_pool_acquire(") && at(slot, "agx_os_wdm_pool_free(&a->os) < (a->prm.pool_overflow ? AGX_WDDM_POOL_TABLE_MIN : need + AGX_WDDM_SLOT_MARGIN)") != NULL);
    /* pool-001: the overflow is on only while the slot is made, under the gate */
    CHECK(before(slot, "agx_os_wdm_set_overflow(&a->os, 1, AGX_WDDM_POOL_TABLE_RESERVE);", "agx_gpu_rctx_pool_acquire(") &&
          before(slot, "agx_gpu_rctx_pool_acquire(", "agx_os_wdm_set_overflow(&a->os, 0, 0);") && before(slot, "agx_os_wdm_set_overflow(&a->os, 0, 0);", "agx_wddm_gate_leave(a);\n    agx_log_hot(&a->os.os, \"agx: CreateContext: status"));
    /* destroy: unlinked, the reference dropped (the last one releases the slot), never failed */
    CHECK(before(dc, "agx_wddm_ctx_unlink(a, c);", "agx_wddm_ctx_drop(a, c, p);"));
    CHECK(at(dc, "agx_gpu_rctx_pool_release(") == NULL); /* only through the drop */
    /* a device or a process that goes with contexts alive drops their references */
    CHECK(at(dd, "agx_wddm_ctx_orphans(d->a, d, NULL);") != NULL);
    CHECK(before(dp, "agx_wddm_ctx_orphans(a, NULL, p);", "agx_wddm_mm_lock(a);"));
    /* the process's tables are unbound from a slot before it is parked: its extents unmapped from them, the record kept for the next context */
    {
        const char *ub = at(src, "static void agx_wddm_proc_unbind(");
        const char *rel = at(src, "static void agx_wddm_slot_release(");

        CHECK(ub && rel);
        CHECK(before(ub, "agx_xl_unbind(&p->xl)", "p->bound_ctx = 0;") && at(ub, "p->vm = keep;") == NULL); /* agx-p1: the record is kept in place, no struct copy */
        CHECK(before(rel, "agx_wddm_proc_unbind(a, p, ctx);", "agx_gpu_rctx_pool_release("));
    }
    free(src);
}

TEST(glue_never_leaves_a_slot_live_because_the_device_gate_was_taken) {
    char *src = slurp("../../win/gpu/agxkmd/wddm/agx_wddm.c");
    const char *rel = at(src, "static void agx_wddm_slot_release(");
    const char *ge = at(src, "static BOOLEAN agx_wddm_gate_enter(AGX_ADAPTER *a)\n{");
    const char *gl = at(src, "static void agx_wddm_gate_leave(AGX_ADAPTER *a)\n{");

    CHECK(src && rel && ge && gl);
    CHECK(at(rel, "InterlockedOr(&a->rel_pending, 1L << slot);") != NULL && at(rel, "agx_wddm_pending_poke(a);") != NULL);
    CHECK(at(ge, "agx_wddm_reap_pending(a);") != NULL);   /* whoever holds the gate next parks it */
    CHECK(at(gl, "agx_wddm_pending_poke(a);") != NULL);   /* and the holder that left before the bit was set does not strand it */
    CHECK(at(src, "slot stays in use for this boot") == NULL); /* the old text: the context's slot was lost for the boot when the gate was taken */
    free(src);
}

TEST(glue_parks_every_live_slot_before_the_detach_and_the_unmap_disarms_the_log_under_its_lock) {
    char *life = slurp("../../win/gpu/agxkmd/wddm/agx_life.c");
    char *os = slurp("../../win/gpu/agxkmd/wddm/agx_os_wdm.c");
    const char *det = at(life, "_Bool agx_life_detach(");
    const char *un = at(os, "void agx_os_wdm_persist_unmap(");

    CHECK(life && os && det && un);
    CHECK(before(det, "agx_gpu_rctx_pool_park_all(g, l->rpool)", "agx_life_detach_refusal(g, w, l)"));
    /* bugcheck 0xD1: the log page lives in the range; the pointer is cleared under log_lock before MmUnmapIoSpace */
    CHECK(before(un, "KeAcquireSpinLock((PKSPIN_LOCK)&w->log_lock, &irql);", "w->logbuf.page = NULL;"));
    CHECK(before(un, "w->logbuf.page = NULL;", "MmUnmapIoSpace(w->persist_va, w->persist_bytes);"));
    CHECK(before(un, "KeReleaseSpinLock((PKSPIN_LOCK)&w->log_lock, irql);", "MmUnmapIoSpace("));
    free(life);
    free(os);
}

TEST(glue_frees_the_crumb_ring_at_unload_and_the_registry_defaults_are_the_new_limit_and_the_tlbi_hook) {
    char *cr = slurp("../../win/gpu/agxkmd/wddm/agx_crumb.c");
    char *ax = slurp("../../win/gpu/agxkmd/wddm/agx_wddm_aux.c");
    const char *fr = at(cr, "void agx_crumb_free(void)");
    const char *put = at(cr, "static void pcr_put(");

    CHECK(cr && ax && fr && put);
    CHECK(before(fr, "KeAcquireSpinLock(&g_pcr_lock, &irql);", "ExFreePoolWithTag(buf, AGX_CRUMB_TAG);") && at(fr, "ExFreePoolWithTag(copy, AGX_CRUMB_TAG);") != NULL);
    CHECK(before(put, "KeAcquireSpinLock(&g_pcr_lock, &irql);", "if (g_pcr.buf != NULL)")); /* checked under the lock the free takes the buffer under */
    CHECK(at(ax, "p->tlbi_mode = 2;") != NULL && at(ax, "p->max_render_ctx = AGX_WDDM_MAX_RENDER_CTX_DEFAULT;") != NULL); /* TLB.md: 2 = the monitor's HVC, EL1 fallback */
    free(cr);
    free(ax);
}

/* ---- pool-001: the tables of a parked slot's last owner go back (agx_uat_ctx_trim) ---- */

TEST(trim_frees_the_empty_leaf_and_pde_tables_of_a_user_context_and_keeps_every_table_that_still_maps_something) {
    static fake_os o;
    static struct agx_uat base, cu;
    const uint64_t own = AGX_RND_S6_BASE + 0x10000;     /* a slot buffer: stays mapped across owners */
    const uint64_t ext1 = 0x10000000000ull + 0x4000000; /* a process extent at 2^40 + 64 MiB: another root entry than the window */
    const uint64_t ext2 = AGX_RND_S6_BASE + 0x8000000;  /* a process-like mapping in the window's root entry, another 32 MiB leaf */
    unsigned freed = 0, before_live;
    uint64_t pa;
    void *pg;

    fake_os_init(&o);
    o.low_pa = 1; /* PAs in the 42-bit leaf field */
    CHECK_EQ(agx_uat_init(&base, &o.os), AGX_OK);
    CHECK_EQ(agx_uat_ctx_init(&cu, &base, &o.os), AGX_OK);
    pg = agx_alloc_coherent(&o.os, AGX_UAT_PAGE, AGX_UAT_PAGE, &pa);
    CHECK(pg != NULL);
    CHECK_EQ(agx_uat_map(&cu, own, pa, AGX_UAT_PAGE, AGX_UAT_CLASS_GPU_RW), AGX_OK);
    before_live = o.live_allocs;
    CHECK_EQ(agx_uat_map(&cu, ext1, pa, AGX_UAT_PAGE, AGX_UAT_CLASS_GPU_RW), AGX_OK); /* new PDE table + mirror + leaf: 3 pages */
    CHECK_EQ(agx_uat_map(&cu, ext2, pa, AGX_UAT_PAGE, AGX_UAT_CLASS_GPU_RW), AGX_OK); /* new leaf: 1 page */
    CHECK_EQ(o.live_allocs, before_live + 4u);
    /* the owner leaves: its extents are unmapped (agx_xl_release), the slot's own mapping stays */
    CHECK_EQ(agx_uat_unmap(&cu, ext1, AGX_UAT_PAGE), AGX_OK);
    CHECK_EQ(agx_uat_unmap(&cu, ext2, AGX_UAT_PAGE), AGX_OK);
    CHECK_EQ(agx_uat_ctx_trim(&cu, &freed), AGX_OK);
    CHECK_EQ(freed, 4u);
    CHECK_EQ(o.live_allocs, before_live);
    CHECK_EQ(cu.root[0][(ext1 >> 36) & 63], 0u);
    CHECK(cu.pde[0][(ext1 >> 36) & 63] == NULL && cu.leaf[0][(ext1 >> 36) & 63] == NULL);
    {
        const unsigned t = (unsigned)((own >> 36) & 63);

        CHECK(cu.root[0][t] & 1);                                            /* the window's root entry is still there */
        CHECK(cu.leaf[0][t][(own >> 25) & 2047] != NULL);                    /* with the leaf of the slot buffer */
        CHECK(cu.leaf[0][t][(own >> 25) & 2047][(own >> 14) & 2047] != 0);
        CHECK(cu.leaf[0][t][(ext2 >> 25) & 2047] == NULL && cu.pde[0][t][(ext2 >> 25) & 2047] == 0);
    }
    /* a second trim finds nothing; the next owner maps again from scratch */
    CHECK_EQ(agx_uat_ctx_trim(&cu, &freed), AGX_OK);
    CHECK_EQ(freed, 0u);
    CHECK_EQ(agx_uat_map(&cu, ext1, pa, AGX_UAT_PAGE, AGX_UAT_CLASS_GPU_RW), AGX_OK);
    /* never on tables the firmware may walk */
    cu.fw_live = 1;
    CHECK_EQ(agx_uat_ctx_trim(&cu, &freed), AGX_EUNRESOLVED);
    CHECK_EQ(freed, 0u);
}

/* pool-002 (M2-PREP 68): every process made a private UAT set (root + PDE + leaf array + leaf = 64 KiB of the reserved pool) and DestroyProcess never gave it back. 200 process
 * cycles on the real core: the allocator's live block count must be flat, and the glue must call the fini. */
TEST(two_hundred_process_cycles_leave_the_pool_flat_the_private_tables_are_freed_at_destroy_process) {
    static fake_os o;
    static struct agx_uat base, cu;
    char *wd = slurp("../../win/gpu/agxkmd/wddm/agx_wddm.c");
    const char *dp = at(wd, "static NTSTATUS AgxDdiDestroyProcess(");
    unsigned before_live, freed = 0;
    uint64_t pa;
    void *pg;

    fake_os_init(&o);
    o.low_pa = 1;
    CHECK_EQ(agx_uat_init(&base, &o.os), AGX_OK);
    pg = agx_alloc_coherent(&o.os, AGX_UAT_PAGE, AGX_UAT_PAGE, &pa);
    CHECK(pg != NULL);
    before_live = o.live_allocs;
    for (unsigned i = 0; i < 200; i++) {
        CHECK_EQ(agx_uat_ctx_init(&cu, &base, &o.os), AGX_OK);
        CHECK_EQ(agx_uat_map(&cu, 0x10000000000ull + 0x4000000, pa, AGX_UAT_PAGE, AGX_UAT_CLASS_GPU_RW), AGX_OK);
        CHECK_EQ(agx_uat_map(&cu, 0x10000000000ull + 0x8000000, pa, AGX_UAT_PAGE, AGX_UAT_CLASS_GPU_RW), AGX_OK); /* a second leaf: still mapped when the process ends */
        CHECK_EQ(o.live_allocs, before_live + 5u);                                                               /* root, PDE, array, 2 leaves */
        CHECK_EQ(agx_uat_ctx_fini(&cu, &freed), AGX_OK);
        CHECK_EQ(freed, 5u);
        CHECK_EQ(o.live_allocs, before_live);
    }
    cu.fw_live = 0;
    CHECK_EQ(agx_uat_ctx_fini(&cu, &freed), AGX_OK); /* a second fini finds nothing */
    CHECK_EQ(freed, 0u);
    CHECK(wd && dp);
    CHECK(before(dp, "agx_vmap_fini(&p->vm);", "agx_uat_ctx_fini(&p->priv_uat"));
    CHECK(before(dp, "agx_uat_ctx_fini(&p->priv_uat", "ExFreePoolWithTag(p, AGX_WDDM_POOL_TAG)"));
    free(wd);
}

TEST(glue_pool_reuses_freed_blocks_and_overflow_blocks_are_kept_and_the_park_trims_the_tables) {
    char *os = slurp("../../win/gpu/agxkmd/wddm/agx_os_wdm.c");
    char *gr = slurp("../../win/gpu/agxkmd/core/agx_gpu_render.c");
    const char *al = at(os, "static void *agx_os_wdm_alloc_coherent(");
    const char *fr = at(os, "static void agx_os_wdm_free_coherent(");
    const char *ds = at(gr, "agx_status agx_gpu_rctx_destroy(");

    CHECK(os && gr && al && fr && ds);
    /* a freed block is taken again before the bump pointer moves */
    CHECK(before(al, "at = agx_os_wdm_pool_take_free(w, bytes, align);", "at = (w->pool_used + align - 1) & ~(align - 1);"));
    /* overflow: only blocks bigger than a table page, kept (never freed) */
    CHECK(at(al, "w->ovf_on && bytes > AGX_OS_WDM_TABLE_PAGE") != NULL);
    CHECK(at(al, "agx_os_wdm_mm_alloc(w, bytes, align, out_pa, 1)") != NULL);
    CHECK(before(fr, "agx_os_wdm_pool_put_free(w,", "an overflow block is kept for the boot"));
    /* the trim runs after the record is removed (park) and the scrub */
    CHECK(before(ds, "agx_gpu_ctx_park(g, rc->ctx);", "agx_rnd_park(") && before(ds, "agx_rnd_park(", "agx_uat_ctx_trim("));
    free(os);
    free(gr);
}

/* agx-p1: a half-made slot (RETRY) is resumed before a new slot is made, its heap is not counted again, and it does not count as live */
TEST(a_half_made_slot_is_picked_before_a_free_one_and_its_heap_is_not_counted_twice) {
    const struct agx_gpu_render_policy drv = agx_gpu_render_policy_driver();
    static struct agx_gpu_rctx_pool p;
    static uint8_t heap[16];

    agx_gpu_rctx_pool_init(&p);
    (void)agx_gpu_rctx_pool_set_limit(&p, 8);
    p.state[0] = AGX_RSLOT_LIVE;
    p.state[3] = AGX_RSLOT_RETRY;
    CHECK_EQ(agx_gpu_rctx_pool_next_heap_bytes(&p, &drv), agx_gpu_render_policy_heap_bytes(&(struct agx_gpu_render_policy){.heap_blocks = AGX_GPU_POLICY_LIGHT_HEAP_BLOCKS})); /* slot 3, heap not made yet */
    p.rc[3].rnd.b[AGX_RB_PMB].va = heap;
    CHECK_EQ(agx_gpu_rctx_pool_next_heap_bytes(&p, &drv), 0u); /* slot 3 already holds its heap */
    CHECK_EQ(agx_gpu_rctx_pool_live(&p), 1u);
    p.state[2] = AGX_RSLOT_PARKED; /* a parked slot still goes first */
    CHECK_EQ(agx_gpu_rctx_pool_next_heap_bytes(&p, &drv), 0u);
}

/* A5: a refusal at the limit returns before any step ran; the result record the caller logs must be zero, not what the caller's stack held */
TEST(acquire_at_the_limit_returns_a_zeroed_result_record) {
    static fake_os o;
    static struct agx_gpu g;
    static struct agx_gpu_rctx_pool p;
    struct agx_gpu_rctx_res res;
    struct agx_gpu_rctx *rc = (struct agx_gpu_rctx *)&res;
    const struct agx_gpu_render_policy pol = agx_gpu_render_policy_driver();
    unsigned char zero[sizeof res] = {0};

    fake_os_init(&o);
    g.dev.os = &o.os;
    agx_gpu_rctx_pool_init(&p);
    CHECK_EQ(agx_gpu_rctx_pool_set_limit(&p, 2), 2u);
    p.state[0] = p.state[1] = AGX_RSLOT_LIVE;
    memset(&res, 0xAA, sizeof res);
    CHECK_EQ(agx_gpu_rctx_pool_acquire(&g, &p, NULL, 1, &pol, &rc, &res), AGX_EPOLICY);
    CHECK(rc == NULL);
    CHECK_MEM(&res, zero, sizeof res);
}
