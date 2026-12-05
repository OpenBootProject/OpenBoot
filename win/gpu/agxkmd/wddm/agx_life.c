// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* See agx_life.h. Ported from sys/agx_sys.c (agxsys_desc_alive, agxsys_att_ctx, agxsys_stamp_base, agxsys_attach, agxsys_ring_inflight, agxsys_detach_refusal, agxsys_detach and the decision block of
 * agxsys_start_hw); the logic and the order of the steps are the same, the device type is the shared struct agx_gpu + agx_os_wdm instead of AGXSYS_DEV, and there is no interrupt object to disconnect (dxgkrnl owns it). */
#include <ntddk.h>
#include <ntstrsafe.h>

#include "agx.h"
#include "agx_attach.h"
#include "agx_bringup.h"
#include "agx_chan.h"
#include "agx_dsm.h"
#include "agx_fwring.h"
#include "agx_gpu.h"
#include "agx_gpu_light.h"
#include "agx_life.h"
#include "agx_attach_rctx.h"
#include "agx_os_wdm.h"
#include "agx_poolrec.h"
#include "agx_regs.h"
#include "agx_rtkit.h"
#include "agx_uat.h"

#define AGX_LIFE_POOL_TAG 'lxgA'

static void life_poolrec_clear(agx_os_wdm *w); /* STALL.md, below */
#define AGX_LIFE_GUARD_RUNNING 0xBAADF1ACu /* firmware data +0x458 while the firmware runs (0xCAFE4B0B asleep) */
#define AGX_LIFE_GUARD_OFF 0x458u

#define AGX_LIFE_STEP(g, l, text) agx_log((g)->dev.os, "agxkmd: stop: step %u %s\n", (unsigned)++(l)->stop_step, (text))

uint64_t agx_life_now_us(void)
{
    LARGE_INTEGER f, c = KeQueryPerformanceCounter(&f);

    return (uint64_t)c.QuadPart * 1000000ull / (uint64_t)f.QuadPart;
}

static _Bool life_has_role1(const struct agx_gpu *g)
{
    return g->bu.fw1 != NULL && g->fw1.stage;
}

static agx_dev *life_role_dev(struct agx_gpu *g, unsigned role)
{
    return role ? &g->fw1.dev : &g->dev;
}

/* one 32-bit word of memory the core does not own (the firmware data region), read through its own short uncached mapping; 0 and FALSE when it cannot be mapped */
static BOOLEAN life_read_guard(uint64_t pa, uint32_t *out)
{
    PHYSICAL_ADDRESS base;
    volatile ULONG *p;

    *out = 0;
    base.QuadPart = (LONGLONG)(pa & ~(uint64_t)(PAGE_SIZE - 1));
    p = (volatile ULONG *)MmMapIoSpaceEx(base, PAGE_SIZE, PAGE_READWRITE | PAGE_NOCACHE);
    if (p == NULL)
        return FALSE;
    *out = READ_REGISTER_ULONG((volatile ULONG *)((PUCHAR)p + (pa & (PAGE_SIZE - 1))));
    MmUnmapIoSpace((PVOID)p, PAGE_SIZE);
    return TRUE;
}

static uint64_t life_guard_pa(const struct agx_regions *rg, unsigned role)
{
    const uint64_t base = rg->present ? rg->base[role ? AGX_RG_GFX1_DATA : AGX_RG_DATA] : 0;

    return base != 0 ? base + AGX_LIFE_GUARD_OFF : 0;
}

_Bool agx_life_asc_run(struct agx_gpu *g, agx_os_wdm *w, unsigned role)
{
    return (agx_rd32(&w->os, g->dev.gfx_base + (role ? AGX_OFF_ASC_GFX1 : AGX_OFF_ASC_GFX) + AGX_ASC_CPU_CONTROL) & AGX_ASC_CPU_CONTROL_RUN) != 0;
}

/* the descriptor says a firmware is up: it is only alive when the guard word of every role the descriptor lists reads 0xBAADF1AC and its CPU_CONTROL has RUN */
static _Bool life_desc_alive(struct agx_gpu *g, agx_os_wdm *w, const struct agx_desc *d, char *why, size_t cap)
{
    for (unsigned r = 0; r < 2; r++) {
        uint32_t guard = 0;
        _Bool run;

        if (!(d->roles_up >> r & 1))
            continue;
        if (!life_read_guard(d->role[r].guard_pa, &guard)) {
            RtlStringCbPrintfA(why, cap, "role %u: the guard word at 0x%llx is not readable", r, (unsigned long long)d->role[r].guard_pa);
            return 0;
        }
        run = agx_life_asc_run(g, w, r);
        if (guard != AGX_LIFE_GUARD_RUNNING || !run) {
            RtlStringCbPrintfA(why, cap, "role %u: guard word 0x%08x (running = 0x%08x), CPU_CONTROL RUN %u", r, guard, AGX_LIFE_GUARD_RUNNING, run ? 1u : 0u);
            return 0;
        }
    }
    return 1;
}

agx_status agx_life_decide(struct agx_gpu *g, agx_os_wdm *w, const struct agx_regions *rg, struct agx_life *l, uint64_t *winram_top, const char *tag)
{
    const uint64_t pbase = rg->present ? rg->base[AGX_RG_DATA_SHARED_RW] : 0, psize = rg->present ? rg->size[AGX_RG_DATA_SHARED_RW] : 0;
    const struct agx_desc *desc = NULL;
    char why[200];
    const char *dwhy = NULL;
    int drc = -1;
    _Bool alive = 0;
    void *early = w->logbuf.page;

    why[0] = 0;
    l->pers = 0;
    l->attached = 0;
    l->desc = NULL;
    if (psize != 0 && agx_os_wdm_persist_map(w, pbase, psize) == AGX_OK) {
        desc = (const struct agx_desc *)agx_os_wdm_persist_desc(w);
        agx_os_wdm_cache_sync(desc, sizeof *desc);
        drc = agx_desc_check(desc, agx_attach_layout_id(), &dwhy);
        if (drc == 0 && (desc->pool_pa != pbase + AGX_OS_WDM_POOL_OFF || desc->pool_bytes != psize - AGX_OS_WDM_POOL_OFF)) {
            drc = 6;
            dwhy = "a different pool";
        }
        if (drc == 0)
            alive = life_desc_alive(g, w, desc, why, sizeof why);
        l->pers = 1;
        l->attached = (drc == 0 && alive);
        agx_os_wdm_logbuf_arm_persist(w, l->attached, early); /* the log goes on in the reserved range: the records of earlier instances stay after an attach */
        if (early != NULL)
            agx_free_coherent(&w->os, early, AGX_LOGBUF_PAGE); /* still an Mm block: the allocator has not switched yet */
        l->pool_high_start = l->attached ? (size_t)desc->pool_high : 0;
        l->rslot_pa = l->attached ? desc->rslot_pa : 0;
        agx_log(&w->os, "agxkmd: version %s, reserved range 0x%llx+0x%llx mapped (descriptor at +0, log at +0x%x, pool at +0x%x)\n", tag, (unsigned long long)pbase, (unsigned long long)psize,
                (unsigned)AGX_OS_WDM_LOG_OFF, (unsigned)AGX_OS_WDM_POOL_OFF);
        agx_log(&w->os, "agxkmd: attach layout 0x%016llx, descriptor layout 0x%016llx%s\n", (unsigned long long)agx_attach_layout_id(),
                (unsigned long long)(desc->magic == AGX_DESC_MAGIC ? desc->layout_id : 0), drc == 5 ? ": DIFFERENT, an in-place swap between these builds needs a reboot" : "");
        if (!l->attached && agx_life_asc_run(g, w, 0)) {
            agx_log(&w->os, "agxkmd: start: REFUSED: the gfx-asc is running (CPU_CONTROL RUN) and there is no usable descriptor (%s%s): a second cold start of the firmware spins; nothing touched\n",
                    drc == 0 ? "not alive: " : "", drc == 0 ? why : drc == -1 ? "none" : (dwhy ? dwhy : "?"));
            return AGX_EPOLICY;
        }
        if (!l->attached) {
            RtlZeroMemory((void *)desc, sizeof *desc); /* a stale or invalid descriptor of an earlier boot is gone before this one writes its own */
            agx_os_wdm_cache_sync(desc, sizeof *desc);
            life_poolrec_clear(w); /* STALL.md: and the pool record behind it */
            agx_os_wdm_pool_enable(w, 0, 0, 0, 0);
            agx_log(&w->os, "agxkmd: start: BOOT (%s%s), the firmware is not running\n", drc == 0 ? "descriptor valid but not alive: " : "no usable descriptor: ", drc == 0 ? why : dwhy ? dwhy : "absent");
        }
    } else {
        agx_log(&w->os, "agxkmd: version %s, no reserved range (_DSM pair 6 0x%llx+0x%llx): every start boots, the firmware cannot be re-attached\n", tag, (unsigned long long)pbase, (unsigned long long)psize);
        if (agx_life_asc_run(g, w, 0)) {
            agx_log(&w->os, "agxkmd: start: REFUSED: the gfx-asc is running (CPU_CONTROL RUN) and there is no reserved range to find a descriptor in; nothing touched\n");
            return AGX_EPOLICY;
        }
        agx_log(&w->os, "agxkmd: start: BOOT (no reserved range)\n");
    }
    if (l->pers && winram_top != NULL)
        *winram_top = *winram_top > pbase + psize ? *winram_top : pbase + psize; /* the pool lies in reserved memory above Windows' own RAM range: it is the RAM the firmware may be handed, too */
    l->desc = desc;
    return AGX_OK;
}

/* STALL.md: the pool free-list record behind the descriptor (core/agx_poolrec.h) */
static struct agx_poolrec *life_poolrec(agx_os_wdm *w)
{
    return w->persist_va != NULL ? (struct agx_poolrec *)((uint8_t *)w->persist_va + AGX_POOLREC_OFF) : NULL;
}

static void life_poolrec_clear(agx_os_wdm *w)
{
    struct agx_poolrec *r = life_poolrec(w);

    if (r == NULL)
        return;
    RtlZeroMemory(r, sizeof *r);
    agx_os_wdm_cache_sync(r, sizeof *r);
}

/* the detach: the free list as it was when the descriptor's pool fields were read (used / high must still be those, else no record: the holes may have changed) */
static void life_poolrec_save(agx_os_wdm *w, const struct agx_desc *desc)
{
    struct agx_poolrec *r = life_poolrec(w);
    struct agx_poolrec_ext *e;
    size_t used = 0, high = 0;
    unsigned n;

    if (r == NULL)
        return;
    e = (struct agx_poolrec_ext *)ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof *e * AGX_OS_WDM_POOL_FREE_N, AGX_LIFE_POOL_TAG);
    if (e == NULL) {
        life_poolrec_clear(w);
        agx_log(&w->os, "agxkmd: stop: no memory for the pool record: the next instance resumes at the high-water mark without this instance's %u free extent(s)\n", w->pool_nfree);
        return;
    }
    n = agx_os_wdm_pool_snapshot(w, e, AGX_OS_WDM_POOL_FREE_N, &used, &high);
    if (used != desc->pool_used || high != desc->pool_high) {
        life_poolrec_clear(w);
        agx_log(&w->os, "agxkmd: stop: the pool moved after the descriptor was captured (used 0x%llx -> 0x%llx, high 0x%llx -> 0x%llx): no pool record\n", (unsigned long long)desc->pool_used,
                (unsigned long long)used, (unsigned long long)desc->pool_high, (unsigned long long)high);
    } else {
        agx_poolrec_build(r, desc->detach_count, desc->pool_pa, desc->pool_bytes, desc->pool_used, desc->pool_high, e, n);
        agx_os_wdm_cache_sync(r, sizeof *r);
        agx_log(&w->os, "agxkmd: stop: pool record: %u free extent(s), %llu KiB below used 0x%llx, %llu KiB between used and high 0x%llx (%u dropped)\n", (unsigned)r->n,
                (unsigned long long)(agx_poolrec_bytes(r->e, r->n) >> 10), (unsigned long long)used, (unsigned long long)((high - used) >> 10), (unsigned long long)high, (unsigned)r->dropped);
    }
    ExFreePoolWithTag(e, AGX_LIFE_POOL_TAG);
}

/* the attach: take the record of the descriptor just adopted, cut what the descriptor names, hand the rest to the allocator, clear the record */
static void life_poolrec_take(agx_os_wdm *w, const struct agx_desc *desc)
{
    struct agx_poolrec *r = life_poolrec(w);
    const unsigned cap = AGX_POOLREC_MAX + 1u + 64u;
    struct agx_poolrec_ext *e;
    const struct agx_desc_rslots *rs = NULL;
    const char *why = NULL;
    unsigned n, n0;
    uint64_t cut, total;
    unsigned long long got;

    if (r == NULL)
        return;
    agx_os_wdm_cache_sync(r, sizeof *r);
    e = (struct agx_poolrec_ext *)ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof *e * cap, AGX_LIFE_POOL_TAG);
    if (e == NULL) {
        life_poolrec_clear(w);
        agx_log(&w->os, "agxkmd: start: ATTACH: no memory to read the pool record: the earlier free extents stay unused\n");
        return;
    }
    n = agx_poolrec_take(r, desc, agx_desc_pool_resume(desc), e, cap, &why);
    if (why != NULL) {
        agx_log(&w->os, "agxkmd: start: ATTACH: pool record not used (%s): the pool resumes at the high-water mark, the earlier free extents stay unused\n", why);
    } else {
        if (desc->rslot_pa >= desc->pool_pa && desc->rslot_bytes >= sizeof *rs && desc->rslot_pa - desc->pool_pa + desc->rslot_bytes <= desc->pool_bytes)
            rs = (const struct agx_desc_rslots *)((const uint8_t *)w->persist_va + AGX_OS_WDM_POOL_OFF + (desc->rslot_pa - desc->pool_pa));
        n0 = n;
        total = agx_poolrec_bytes(e, n);
        cut = agx_poolrec_cut_refs(e, &n, cap, desc, rs);
        got = agx_os_wdm_pool_seed(w, e, n);
        agx_log(&w->os, "agxkmd: start: ATTACH: pool record of detach %u: %u extent(s) %llu KiB, %llu KiB cut (named by the descriptor), %u extent(s) %llu KiB back in the free list; pool used now 0x%llx\n",
                (unsigned)r->detach_count, n0, (unsigned long long)(total >> 10), (unsigned long long)(cut >> 10), n, got >> 10, (unsigned long long)w->pool_used);
    }
    ExFreePoolWithTag(e, AGX_LIFE_POOL_TAG);
    life_poolrec_clear(w); /* taken once: a crashed instance must not hand the same holes out again */
}

/* the host structures of this instance for agx_desc_capture / agx_attach_adopt */
static void life_att_ctx(struct agx_gpu *g, agx_os_wdm *w, const struct agx_regions *rg, struct agx_attach_ctx *c)
{
    const _Bool has1 = life_has_role1(g);

    RtlZeroMemory(c, sizeof *c);
    c->dev[0] = &g->dev;
    c->dev[1] = has1 ? &g->fw1.dev : NULL;
    c->uat = &g->uat;
    c->mm = &g->mm;
    c->fw = &g->fw;
    c->rtkit[0] = &g->rtkit;
    c->rtkit[1] = has1 ? &g->fw1.rtkit : NULL;
    c->chans = &g->chans;
    c->ksm = &g->ksm;
    c->rnd = &g->rnd;
    c->guard_pa[0] = life_guard_pa(rg, 0);
    c->guard_pa[1] = life_guard_pa(rg, 1);
    c->pool_pa = w->persist_pa + AGX_OS_WDM_POOL_OFF;
    c->pool_bytes = w->persist_bytes - AGX_OS_WDM_POOL_OFF;
    c->pool_used = w->pool_used;
    c->pool_high = w->pool_high;
    c->pool_allocs = w->pool_allocs;
    c->pool_leaked_frees = w->pool_leaked;
    c->boot_word = AGX_GPU_START_WORD;
    c->init_magic = g->fw.params.init_magic;
    c->dm_done = g->dm_done;
    c->rnd_queues = g->rnd.queues;
    c->map_phys = w->os.map_phys;
    c->unmap_phys = w->os.unmap_phys;
}

/* the next stamp values from the stamp words the firmware wrote: a value must never equal the word that is there now (the monitor's att_stamp_base) */
static void life_stamp_base(struct agx_gpu *g, agx_os_wdm *w)
{
    const volatile uint32_t *p = (const volatile uint32_t *)g->ksm.b[AGX_KSM_B_STAMP].va;
    uint32_t w0, ww[2];

    if (p == NULL)
        return;
    agx_dcache_clean(&w->os, (const void *)p, 16);
    w0 = p[0];
    ww[0] = p[1];
    ww[1] = p[2];
    if (w0 >= 0x5a5a0001u && w0 - 0x5a5a0000u < 0x100000u)
        g->nops = w0 - 0x5a5a0000u;
    for (unsigned i = 0; i < 2; i++) {
        const uint32_t v = ww[i];
        uint32_t n = 0;

        if (v >= 0x5a5a3000u && v - 0x5a5a3000u < 0x100000u)
            n = (v - 0x5a5a3000u) / 4u + 1u;
        else if (v >= 0x5a5a1000u && v - 0x5a5a1000u < 0x100000u)
            n = (v - 0x5a5a1000u) / 2u + 1u;
        if (n > g->rnd.job_n)
            g->rnd.job_n = n;
    }
}

agx_status agx_life_attach(struct agx_gpu *g, agx_os_wdm *w, const struct agx_regions *rg, struct agx_life *l, const struct agx_gpu_light_cfg *cfg)
{
    const struct agx_desc *desc = l->desc;
    struct agx_gpu_in in;
    struct agx_attach_ctx c;
    struct agx_desc *scratch;
    agx_status st;
    uint32_t us[2] = {0, 0};
    size_t diff = 0;
    uint64_t t0 = agx_life_now_us();

    agx_gpu_light_inputs(&in, cfg);
    if (desc->boot_word != AGX_GPU_START_WORD || in.ksm_r6 != ((desc->flags & AGX_DESC_F_GPU_R6) != 0) || in.ksm_cs_user != ((desc->flags & AGX_DESC_F_CS_USER) != 0) ||
        (in.ksm_gen_layout || in.ksm_gen_valloc) != ((desc->flags & AGX_DESC_F_GEN_LAYOUT) != 0) || in.fw1_boot != ((desc->flags & AGX_DESC_F_FW1_PRESENT) != 0)) {
        agx_log(&w->os, "agxkmd: start: ATTACH refused: the descriptor's boot word %llu (flags 0x%x) is not this driver's %llu\n", (unsigned long long)desc->boot_word, (unsigned)desc->flags,
                (unsigned long long)AGX_GPU_START_WORD);
        return AGX_EPOLICY;
    }
    {
        /* M2-PREP 41: a descriptor of the int-002 driver names a slot block just past its recorded pool end; the pool resumes above it so nothing overwrites it before the adopt checks it */
        const uint64_t resume = agx_desc_pool_resume(desc), rec = desc->pool_high > desc->pool_used ? desc->pool_high : desc->pool_used;

        if (resume != rec)
            agx_log(&w->os, "agxkmd: start: ATTACH: the parked render slot block at pa 0x%llx lies past the recorded pool end 0x%llx: the pool resumes at +0x%llx above it\n", (unsigned long long)desc->rslot_pa,
                    (unsigned long long)(desc->pool_pa + rec), (unsigned long long)resume);
        agx_os_wdm_pool_enable(w, (size_t)resume, (size_t)desc->pool_high, desc->pool_allocs, desc->pool_leaked_frees);
    }
    if (agx_gpu_setup(g, &w->os, &in, cfg->winram_top) != 0) {
        agx_log(&w->os, "agxkmd: start: ATTACH failed wiring the device (the extent table refused)\n");
        return AGX_EINVAL;
    }
    g->bu.logbuf = agx_logbuf_armed(&w->logbuf) ? &w->logbuf : NULL;
    life_att_ctx(g, w, rg, &c);
    c.dev[1] = (desc->roles_up & 2u) ? &g->fw1.dev : NULL;
    c.rtkit[1] = (desc->roles_up & 2u) ? &g->fw1.rtkit : NULL;
    st = agx_attach_adopt(desc, &c);
    if (st != AGX_OK) {
        agx_log(&w->os, "agxkmd: start: ATTACH failed rebuilding the host structures: status %d (the firmware was not touched)\n", (int)st);
        return st;
    }
    g->dm_done = c.dm_done;
    g->rnd.queues = c.rnd_queues;
    if (l->rpool != NULL) {
        unsigned dropped = 0;

        /* a parked context that cannot be adopted is dropped (logged with its PA and the pool range) and the start goes on: a stale descriptor entry must never brick an in-place replace */
        st = agx_attach_adopt_rctx(desc, g, l->rpool, &dropped);
        agx_log(&w->os, "agxkmd: start: ATTACH adopted %u of %u parked render context(s) from the descriptor: status %d, %u dropped%s\n", (unsigned)desc->rslot_n - dropped, (unsigned)desc->rslot_n, (int)st,
                dropped, dropped != 0 ? " (the start continues without them)" : "");
        {
            /* SLOTPARK: the slots an earlier instance made and did not carry, counted once here (the acquire would find them one by one) */
            const unsigned q = agx_gpu_rctx_pool_quarantine_stale(g, l->rpool);
            unsigned nb = 0, nf = 0;

            for (unsigned k = 0; k < AGX_GPU_RCTX_SLOTS; k++) {
                nb += l->rpool->state[k] == AGX_RSLOT_BROKEN;
                nf += l->rpool->state[k] == AGX_RSLOT_FREE;
            }
            agx_log(&w->os, "agxkmd: start: ATTACH render slots: %u adopted, %u quarantined now (made by an earlier instance of this boot, not carried over), %u lost in all, %u free\n",
                    (unsigned)desc->rslot_n - dropped, q, nb, nf);
        }
        st = AGX_OK;
    }
    g->bu.reached = AGX_BS_READY;
    if (desc->roles_up & 2u) {
        g->fw1.stage = 1;
        g->fw1.mapped = 1;
        g->bu.fw1 = &g->fw1;
    }
    g->ksm_on = g->bu.ksm != NULL;
    life_stamp_base(g, w);
    /* the rebuilt structures must say what the descriptor says: capture again and compare byte for byte */
    scratch = (struct agx_desc *)ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof *scratch, AGX_LIFE_POOL_TAG);
    if (scratch != NULL) {
        life_att_ctx(g, w, rg, &c);
        c.dev[1] = (desc->roles_up & 2u) ? &g->fw1.dev : NULL;
        c.rtkit[1] = (desc->roles_up & 2u) ? &g->fw1.rtkit : NULL;
        c.pool_used = desc->pool_used;
        if (agx_desc_capture(scratch, &c) != AGX_OK) {
            diff = (size_t)-1;
        } else {
            if (l->rpool != NULL) {
                uint64_t xpa = desc->rslot_pa; /* the same block: a re-capture must not make another one */

                (void)agx_desc_capture_rctx(scratch, g, l->rpool, &xpa);
            }
            scratch->detach_count = desc->detach_count;
            scratch->pool_used = desc->pool_used;
            agx_desc_seal(scratch);
            if (scratch->crc != desc->crc)
                for (diff = 0; diff < sizeof *desc && ((const uint8_t *)scratch)[diff] == ((const uint8_t *)desc)[diff]; diff++)
                    ;
        }
        ExFreePoolWithTag(scratch, AGX_LIFE_POOL_TAG);
    }
    agx_log(&w->os, "agxkmd: start: ATTACH rebuilt %u init buffers, %u extents, %u uat mirrors, %u ksm buffers, render %s, stamps nops %u job_n %u; re-captured descriptor %s\n", (unsigned)desc->fw_n_res,
            (unsigned)g->mm.n, (unsigned)desc->uat_n_mirror, (unsigned)desc->ksm_n, g->rnd.allocated ? "adopted" : "none", (unsigned)g->nops, (unsigned)g->rnd.job_n, diff == 0 ? "== the stored one" : "DIFFERS from the stored one");
    if (diff != 0)
        agx_log(&w->os, "agxkmd: start: ATTACH re-captured descriptor differs at byte %lld of %u\n", (long long)(diff == (size_t)-1 ? -1 : (long long)diff), (unsigned)sizeof *desc);
    life_poolrec_take(w, desc); /* STALL.md: the old instance's free extents (after the adopt: what it re-made is above the resume point) */
    /* wake the quiesced roles, role 0 then role 1, as `agxfw resume` does */
    st = agx_rtkit_ap_on(&g->dev, 0, AGX_LIFE_ACK_WAIT_US, &us[0]);
    if (st == AGX_OK && (desc->roles_up & 2u))
        st = agx_rtkit_ap_on(&g->fw1.dev, 1, AGX_LIFE_ACK_WAIT_US, &us[1]);
    if (st != AGX_OK) {
        agx_log(&w->os, "agxkmd: start: ATTACH failed at the resume: AP_PWR_STATE on status %d (role 0 ack ~%u us, role 1 ~%u us)\n", (int)st, (unsigned)us[0], (unsigned)us[1]);
        return st;
    }
    g->ready = !agx_faulted(&w->os);
    agx_wake_reset_init(&g->wr, AGX_WAKE_RESET_OFF);
    g->rings = agx_fwring_bind(&g->fwr, &g->fw) == AGX_OK;
    (void)agx_fwring_bind_role(&g->fwr1, &g->fw, 1);
    {
        unsigned n = 0;

        for (unsigned k = 0; k < 4; k++)
            n += agx_gpu_drain_both(g);
        agx_log(&w->os, "agxkmd: start: ATTACH resumed, ack role 0 ~%u us role 1 ~%u us, event rings %u entr%s drained (rings %s), %llu us\n", (unsigned)us[0], (unsigned)us[1], n, n == 1 ? "y" : "ies",
                g->rings ? "bound" : "NOT bound", (unsigned long long)(agx_life_now_us() - t0));
    }
    return g->ready ? AGX_OK : AGX_EIO;
}

_Bool agx_life_ring_inflight(struct agx_gpu *g, agx_os_wdm *w)
{
    for (unsigned i = 0; i < AGX_CHAN_RINGS; i++) {
        const struct agx_chan_ring *r = &g->chans.ring[i];

        if (r->hdr == NULL)
            continue;
        agx_dcache_clean(&w->os, r->hdr, sizeof *r->hdr);
        if (r->hdr->read != r->hdr->write)
            return 1;
    }
    return 0;
}

const char *agx_life_detach_refusal(struct agx_gpu *g, agx_os_wdm *w, const struct agx_life *l)
{
    if (!l->pers)
        return "no reserved range";
    if (!g->ready)
        return "no ready firmware";
    if (g->dev.sapt_fatal)
        return "the SAPT fatal latch is set";
    for (unsigned i = 0; i < AGX_GPU_UCTX_N; i++)
        if (g->uctx[i].ready)
            return "a user context exists (tlbi_asid is not available under Windows)";
    if (agx_life_ring_inflight(g, w))
        return "a ring entry is still in flight";
    if (g->uat.fw_live && g->fw.res[AGX_FWRES_T2].va != NULL && agx_gpu_rec_u32(g, AGX_GPU_REC_ST) != 0)
        return "the recovery handshake state is not 0";
    if (g->rnd.prepared)
        return "a render job is prepared and not kicked";
    return NULL;
}

_Bool agx_life_detach(struct agx_gpu *g, agx_os_wdm *w, const struct agx_regions *rg, struct agx_life *l, const char *via)
{
    struct agx_attach_ctx c;
    struct agx_rtkit_susp ps;
    struct agx_desc *desc = (struct agx_desc *)agx_os_wdm_persist_desc(w);
    const _Bool has1 = life_has_role1(g);
    const unsigned order[2] = {1, 0};
    uint64_t t0 = agx_life_now_us(), t1;
    size_t left;
    agx_status st;
    unsigned n = 0;
    const char *why;

    if (l->rpool != NULL) {
        /* contexts task: a LIVE render slot was not carried over (its firmware channels stayed registered, its heap stayed in the pool for good) and a ready user context refuses the detach below: every
         * in-place reinstall with a context alive (ShellHost holds two of them) cost two slots of pool memory. Nothing submits any more here: park them, the descriptor carries them. */
        const unsigned bad = agx_gpu_rctx_pool_park_all(g, l->rpool);

        if (bad != 0)
            agx_log(&w->os, "agxkmd: stop: %u render slot(s) could not be parked (a job has not stamped); they are lost for the next instance\n", bad);
    }
    why = agx_life_detach_refusal(g, w, l);

    if (why != NULL)
        agx_log(&w->os, "agxkmd: stop: detach (%s) with: %s; quiescing anyway\n", via, why);
    AGX_LIFE_STEP(g, l, "detach: disarm both outboxes (the ISR / DPC side leaves the device alone)");
    for (unsigned i = 0; i < 2; i++) {
        const unsigned role = order[i];

        if (role == 1 && !has1)
            continue;
        st = agx_rtkit_rx_disarm(life_role_dev(g, role));
        if (st != AGX_OK) {
            agx_log(&w->os, "agxkmd: stop: detach FAILED: role %u rx disarm status %d\n", role, (int)st);
            return 0;
        }
    }
    AGX_LIFE_STEP(g, l, "detach: quiesce the roles (AP_PWR_STATE)");
    for (unsigned i = 0; i < 2; i++) {
        const unsigned role = order[i];

        if (role == 1 && !has1)
            continue;
        st = agx_rtkit_suspend(life_role_dev(g, role), role, AGX_RTKIT_SUSPEND_AP_ONLY, AGX_LIFE_ACK_WAIT_US, &ps);
        agx_log(&w->os, "agxkmd: stop: quiesce role %u: AP_PWR_STATE %s (ack ~%u us), %u other word(s)\n", role, ps.ap_st == AGX_OK ? "acked" : "NO ACK", (unsigned)ps.ap_ack_us, (unsigned)ps.other);
        if (st != AGX_OK) {
            agx_log(&w->os, "agxkmd: stop: detach FAILED at the quiesce of role %u (status %d); no descriptor written\n", role, (int)st);
            return 0;
        }
        n++;
    }
    AGX_LIFE_STEP(g, l, "detach: capture the descriptor");
    if (l->rpool != NULL) {
        /* SLOTPARK2: the slot block (~70 KiB) must be IN the pool: with the pool down to its table reserve an overflow block would be refused by the capture and no slot carried */
        const int ovf = w->ovf_on;
        const size_t ovf_res = w->ovf_reserve;

        agx_os_wdm_set_overflow(w, 0, 0);
        (void)agx_desc_rctx_reserve(g, l->rpool, &l->rslot_pa); /* a pool allocation: before life_att_ctx reads the pool end into the descriptor (M2-PREP 41) */
        agx_os_wdm_set_overflow(w, ovf, ovf_res);
    }
    life_att_ctx(g, w, rg, &c);
    RtlZeroMemory(desc, sizeof *desc);
    st = agx_desc_capture(desc, &c);
    if (st == AGX_OK && l->rpool != NULL) {
        const unsigned nr = agx_desc_capture_rctx(desc, g, l->rpool, &l->rslot_pa);
        unsigned made = 0;

        for (unsigned k = 0; k < AGX_GPU_RCTX_SLOTS; k++)
            made += l->rpool->state[k] != AGX_RSLOT_FREE;
        unsigned live = 0, rel = 0;

        for (unsigned k = 0; k < AGX_GPU_RCTX_SLOTS; k++)
            if (l->rpool->carried >> k & 1u) {
                live += l->rpool->stop_live >> k & 1u;
                rel += !(l->rpool->stop_live >> k & 1u);
            }
        /* SLOTPARK: the census a hardware run counts: every slot that is not FREE and not carried is quarantined by the next instance.
         * SLOTPARK2: carried live = parked by this stop, carried free = released by their owners earlier in the boot (both are reused by the next instance, none registers again) */
        agx_log(&w->os, "agxkmd: stop: %u parked render context(s) carried over in the descriptor (carried live %u, carried free %u); %u made slot(s) not carried (%u unstamped)\n", nr, live, rel,
                made - nr, agx_gpu_rctx_pool_dying(l->rpool));
    }
    if (st != AGX_OK) {
        RtlZeroMemory(desc, sizeof *desc);
        agx_os_wdm_cache_sync(desc, sizeof *desc);
        agx_log(&w->os, "agxkmd: stop: detach FAILED capturing the descriptor (status %d); the firmware is quiesced, no descriptor: the next start cannot attach\n", (int)st);
        return 0;
    }
    AGX_LIFE_STEP(g, l, "detach: seal and write the descriptor through");
    desc->detach_count = l->cycle + 1u;
    agx_desc_seal(desc);
    agx_os_wdm_cache_sync(desc, sizeof *desc); /* written through to memory: the next instance reads it from RAM, not from this core's cache */
    life_poolrec_save(w, desc); /* STALL.md: the free list goes with it (before, every replace lost it) */
    t1 = agx_life_now_us();
    left = w->pool_high - l->pool_high_start;
    agx_log(&w->os, "agxkmd: stop: DETACHED (%s) cycle %u in %llu us, %u role(s), descriptor %u B crc 0x%08x, pool high 0x%llx of 0x%llx, +%llu KiB left behind, allocs %u leaked %u\n", via,
            (unsigned)desc->detach_count, (unsigned long long)(t1 - t0), n, (unsigned)desc->size, (unsigned)desc->crc, (unsigned long long)desc->pool_high, (unsigned long long)desc->pool_bytes,
            (unsigned long long)(left >> 10), (unsigned)desc->pool_allocs, (unsigned)desc->pool_leaked_frees);
    AGX_LIFE_STEP(g, l, "detach: forget the instance, unmap");
    agx_rp2_set_big(NULL); /* the one runtime static of the core (the replay generator's pointer into the KSM BIG buffer): forgotten with the instance, set again by the next adopt */
    InterlockedExchange(&l->hw_up, 0);
    l->detached = 1;
    agx_os_wdm_cache_sync((const uint8_t *)w->persist_va + AGX_OS_WDM_LOG_OFF, AGX_LOGBUF_PAGE);
    if (l->snap != NULL)
        (void)agx_os_wdm_logbuf_copy(w, l->snap, AGX_LOGBUF_PAGE); /* the control device serves this copy once the adapter is gone */
    agx_os_wdm_logbuf_disarm(w); /* the last line is in the page */
    if (agx_rtkit_rx_armed(&g->dev) || (has1 && agx_rtkit_rx_armed(&g->fw1.dev)))
        return 1; /* the windows stay mapped when an outbox could not be disarmed: nothing may unmap under an ISR */
    agx_os_wdm_unmap_all(w);
    agx_os_wdm_persist_unmap(w);
    return 1;
}
