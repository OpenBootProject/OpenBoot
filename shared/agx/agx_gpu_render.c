/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The GPU's render-side loops (S9 of the driver-night refactor), moved from the EL2 monitor. A separate object from agx_gpu.c so that an image built without
 * render code (openboot/Makefile AGX_RENDER=0, AGX_RENDER_OFF) does not reference agx_render.c. */
#include "agx_gpu.h"

/* ---- S9, first part: render queue setup (moved from agx_fwboot_render case 3) ---- */

_Bool agx_gpu_render_chan_done(struct agx_gpu *g)
{
    return agx_rnd_chan_done(&g->chans, &g->rnd);
}

agx_status agx_gpu_render_queues(struct agx_gpu *g, uint32_t ms, uint32_t *events, uint32_t *drained, uint32_t *steps)
{
    uint32_t t;
    agx_status st;
    struct agx_nap nap;
    const uint64_t t0 = agx_now_ticks(g->dev.os);

    g->ksm.uma_bind = g->uma_bind;
    st = agx_rnd_chan_setup(&g->dev, &g->chans, &g->ksm, &g->rnd);
    agx_gpu_nap_begin(g, &nap);
    for (t = 0; st == AGX_OK && agx_gpu_nap_left(g, t, t0, ms, 1000) && !agx_faulted(g->dev.os) && !agx_gpu_render_chan_done(g); t++) {
        uint32_t e = 0;

        (void)agx_gpu_poll_rtkit(g, &e);
        *events += e;
        if (g->rings)
            *drained += agx_gpu_drain_both(g);
        if (agx_gpu_nap_on(g) && agx_gpu_render_chan_done(g))
            break; /* mode 0 keeps its one more delay */
        agx_gpu_nap(g, &nap, 1000000u, 1000);
    }
    agx_gpu_nap_end(g, &nap, agx_gpu_render_chan_done(g));
    g->rnd.queues = st == AGX_OK && agx_gpu_render_chan_done(g);
    *steps = t;
    return st;
}

agx_status agx_gpu_render_chain_bind(struct agx_gpu *g, uint32_t ms, uint32_t *events, uint32_t *drained, uint32_t *steps)
{
    uint32_t t;
    agx_status st;
    struct agx_nap nap;
    const uint64_t t0 = agx_now_ticks(g->dev.os);

    g->ksm.uma_bind = g->uma_bind;
    st = agx_rnd_chain_bind(&g->dev, &g->chans, &g->ksm, &g->rnd);
    agx_gpu_nap_begin(g, &nap);
    for (t = 0; st == AGX_OK && agx_gpu_nap_left(g, t, t0, ms, 1000) && !agx_faulted(g->dev.os) && !agx_gpu_render_chan_done(g); t++) {
        uint32_t e = 0;

        (void)agx_gpu_poll_rtkit(g, &e);
        *events += e;
        if (g->rings)
            *drained += agx_gpu_drain_both(g);
        if (agx_gpu_nap_on(g) && agx_gpu_render_chan_done(g))
            break;
        agx_gpu_nap(g, &nap, 1000000u, 1000);
    }
    agx_gpu_nap_end(g, &nap, agx_gpu_render_chan_done(g));
    if (st == AGX_OK && !agx_gpu_render_chan_done(g))
        st = AGX_ETIMEDOUT;
    if (st == AGX_OK)
        g->rnd.chain.unbound = 0;
    *steps = t;
    return st;
}

static uint32_t knobv_q3d(const struct agx_rnd *r)
{
    return (uint32_t)(r->cfg.set[AGX_RK_Q_3D] ? r->cfg.v[AGX_RK_Q_3D] : agx_rnd_knob_default(AGX_RK_Q_3D));
}

/* ---- S9b: staging, the type-6 reply, the run loop (moved from rnd_replay, rnd_event6, rnd_run, rnd_after_type4) ---- */

void agx_gpu_render_params_default(const struct agx_gpu *g, uint32_t which, struct agx_gpu_render_params *p)
{
#define KNOB(id) (g->rnd.cfg.set[id] ? g->rnd.cfg.v[id] : agx_rnd_knob_default(id))
    p->which = which;
    p->force_run = 0;
    p->n = 0;
    p->ev6_seen = NULL;
    p->grow = KNOB(AGX_RK_GROW);
    p->pm_expose = g->rnd.cfg.set[AGX_RK_PM_EXPOSE] && g->rnd.cfg.v[AGX_RK_PM_EXPOSE] ? g->rnd.cfg.v[AGX_RK_PM_EXPOSE] : 0;
    p->t4_wait = KNOB(AGX_RK_T4_WAIT);
    p->rec_after = KNOB(AGX_RK_REC_AFTER);
    p->chain_n = 0;
#undef KNOB
}

struct agx_gpu_render_policy agx_gpu_render_policy_driver(void)
{
    struct agx_gpu_render_policy p = {.heap_blocks = AGX_GPU_POLICY_HEAP_BLOCKS, .listed_blocks = AGX_GPU_POLICY_LISTED_BLOCKS, .grow = 1, .ta_pmflag = 1};

    return p;
}

uint64_t agx_gpu_render_policy_heap_bytes(const struct agx_gpu_render_policy *p)
{
    return (uint64_t)p->heap_blocks * agx_rnd_knob_default(AGX_RK_PM_BLOCK_BYTES);
}

uint64_t agx_gpu_render_policy_pool_bytes(const struct agx_gpu_render_policy *p)
{
    return p->listed_blocks < p->heap_blocks ? (uint64_t)(p->heap_blocks - p->listed_blocks) * agx_rnd_knob_default(AGX_RK_PM_BLOCK_BYTES) : 0;
}

void agx_gpu_render_policy_apply_create(struct agx_rnd_cfg *cfg, const struct agx_gpu_render_policy *p)
{
    (void)agx_rnd_cfg_set(cfg, AGX_RK_PM_BLOCKS, p->heap_blocks);
    (void)agx_rnd_cfg_set(cfg, AGX_RK_PM_EXPOSE, p->listed_blocks);
    (void)agx_rnd_cfg_set(cfg, AGX_RK_GROW, p->grow);
    (void)agx_rnd_cfg_set(cfg, AGX_RK_TA_PMFLAG, p->ta_pmflag);
}

_Bool agx_gpu_render_policy_apply_run(struct agx_rnd_cfg *cfg, const struct agx_gpu_render_policy *p)
{
    const uint64_t blocks = cfg->set[AGX_RK_PM_BLOCKS] ? cfg->v[AGX_RK_PM_BLOCKS] : agx_rnd_knob_default(AGX_RK_PM_BLOCKS);
    _Bool did = 0;

    if (!cfg->set[AGX_RK_PM_EXPOSE] || cfg->v[AGX_RK_PM_EXPOSE] == 0 || cfg->v[AGX_RK_PM_EXPOSE] >= blocks)
        return 0; /* no pool: nothing to answer a request with */
    if (!cfg->set[AGX_RK_GROW]) {
        did |= agx_rnd_cfg_set(cfg, AGX_RK_GROW, p->grow) == AGX_OK;
    }
    if (!cfg->set[AGX_RK_TA_PMFLAG])
        did |= agx_rnd_cfg_set(cfg, AGX_RK_TA_PMFLAG, p->ta_pmflag) == AGX_OK;
    return did;
}

agx_status agx_gpu_render_stage(struct agx_gpu *g, const void *img, size_t len, unsigned mode)
{
    return agx_rnd_replay(&g->dev, &g->mm, &g->rnd, img, len, mode);
}

agx_status agx_gpu_render_pre_set(struct agx_gpu *g, const struct agx_rnd_pre *pre, unsigned n)
{
    return agx_rnd_rpl_pre_set(&g->dev, &g->rnd, pre, n);
}

int64_t agx_gpu_render_stage_off(const struct agx_gpu *g, uint64_t gpu, uint32_t len)
{
    for (unsigned i = 0; i < g->rnd.rpl.nseg; i++)
        if (gpu >= g->rnd.rpl.src[i] && gpu - g->rnd.rpl.src[i] <= g->rnd.rpl.size[i] && len <= g->rnd.rpl.size[i] - (gpu - g->rnd.rpl.src[i]))
            return (int64_t)g->rnd.rpl.off[i] + (int64_t)(gpu - g->rnd.rpl.src[i]);
    return -1;
}

/* merge of a feature branch (2ad55dba, the monitor's rnd_ev6_dwords): the dwords of request number `seen` (1-based, as fwr.memreqs counts), so that two instances' requests drained
 * together are told apart (agx_fwring_memreq_nth); the newest alone is the fallback (a request more than AGX_FWR_MEMREQ_Q behind, or a number that was not seen) */
const uint32_t *agx_gpu_render_event6_dwords(const struct agx_gpu *g, uint32_t seen, uint32_t *n)
{
    const uint32_t *e = agx_fwring_memreq_nth(&g->fwr, seen);

    if (n != NULL)
        *n = e != NULL ? seen : (uint32_t)g->fwr.memreqs;
    return e != NULL ? e : g->fwr.memreq;
}

void agx_gpu_render_event6_decode(const struct agx_gpu *g, uint32_t seen, struct agx_rnd_grow *d)
{
    agx_rnd_grow_decode(agx_gpu_render_event6_dwords(g, seen, NULL), d);
}

/* the counters of the job (struct agx_rnd.gj_*) of the instance that is g->rnd: one per request, whoever serves it (merge of 2ad55dba: the monitor's rnd_event6_count, now in the one reply) */
static void event6_count(struct agx_gpu *g, const struct agx_gpu_event6 *r)
{
    g->rnd.gj_req++;
    if (!r->answered)
        g->rnd.gj_unanswered++;
    else if (r->grown)
        g->rnd.gj_ok++;
    else
        g->rnd.gj_denied++;
}

void agx_gpu_render_event6_reply(struct agx_gpu *g, const struct agx_gpu_render_params *p, const struct agx_rnd_grow *d, struct agx_gpu_event6 *r)
{
    uint32_t grown = p->grow == 1 ? 1 : 0;
    uint64_t val[AGX_RK_COUNT];
    agx_devctl_entry de = {.opcode = AGX_DC_PM_MEMORY_GRANT_REPLY};
    agx_status st = AGX_OK;
    unsigned have;

    r->answered = 0;
    r->grown = 0;
    r->no_block = 0;
    r->expose_st = AGX_OK;
    r->reply_st = AGX_OK;
    if (p->grow == 0) {
        event6_count(g, r);
        return;
    }
    r->answered = 1;
    have = g->rnd.exposed ? g->rnd.exposed : (unsigned)p->pm_expose;
    if (grown) {
        st = agx_rnd_resolve(&g->rnd.cfg, &g->rnd.lay, val);
        if (have == 0)
            have = (unsigned)val[AGX_RK_PM_BLOCKS];
        if (st == AGX_OK && have < val[AGX_RK_PM_BLOCKS])
            st = agx_rnd_pm_expose(val, &g->rnd.lay, g->rnd.b[AGX_RB_PML].va, (uint32_t)g->rnd.b[AGX_RB_PML].bytes, have, have + 1);
        else
            st = AGX_EINVAL; /* nothing left to list */
        if (st == AGX_OK) {
            g->rnd.exposed = have + 1;
            if (val[AGX_RK_PM_FWBL]) {
                agx_rnd_pm_advance(g->rnd.b[AGX_RB_PMS].va, have + 1);
                agx_dcache_clean(g->dev.os, g->rnd.b[AGX_RB_PMS].va, g->rnd.b[AGX_RB_PMS].bytes);
            }
            agx_dcache_clean(g->dev.os, g->rnd.b[AGX_RB_PML].va, g->rnd.b[AGX_RB_PML].bytes);
        } else {
            grown = 0;
            r->no_block = 1;
            r->expose_st = st;
        }
    }
    agx_rnd_grow_reply(d, grown, de.payload);
    st = agx_gpu_devctl_send(g, &de, 0, NULL); /* ICACHE.md: 0x08 is a power-asserted opcode: the cookie is bumped as macOS does (DevctlPwrCookie 0 = not) */
    r->grown = grown;
    r->reply_st = st;
    event6_count(g, r);
}

static void render_service_event6(struct agx_gpu *g, const struct agx_gpu_render_params *p, const struct agx_gpu_render_hooks *h, uint32_t *seen)
{
    while (*seen < g->fwr.memreqs) {
        struct agx_rnd_grow d;
        struct agx_gpu_event6 r;

        const unsigned cur = g->rnd.chain.cur;
        int sl;

        (*seen)++;
        agx_gpu_render_event6_decode(g, *seen, &d);
        if (h != NULL && h->on_event6 != NULL)
            h->on_event6(h->ctx, &d);
        /* CHAIN stage 1: the request names the HW-buffer ID of the pass that asks; that pass's slot owns the page list and PM state the block is listed in (an ID that is none of this instance's: today's reply on
         * whatever is selected) */
        sl = agx_rnd_chain_slot_of(&g->rnd, d.slot);
        if (sl >= 0)
            agx_rnd_slot_select(&g->rnd, (unsigned)sl);
        agx_gpu_render_event6_reply(g, p, &d, &r);
        if (sl >= 0)
            agx_rnd_slot_select(&g->rnd, cur);
        if (h != NULL && h->on_event6_done != NULL)
            h->on_event6_done(h->ctx, &r);
    }
}

/* ---- PERF.md section 9: LAT4 and KickSpinUs ---- */

static uint32_t kicklat_pstate(struct agx_gpu *g)
{
    uint32_t st = 0;

    return agx_gpu_perf_state(g, &st) ? st : 0xffffffffu;
}

static uint32_t kicklat_e71c(struct agx_gpu *g)
{
    if (g->fw.res[AGX_FWRES_T2].va == NULL)
        return 0xffffffffu;
    agx_gpu_rec_sync(g, AGX_E730_E71C);
    return *(volatile uint32_t *)(agx_gpu_rec_blk(g) + AGX_E730_E71C);
}

/* before the doorbells: what role 0 / GFX1 hold, GFX1's tick clock against ours (DRAM words only, no GPU register), the job's two kick entries */
static void kicklat_before(struct agx_gpu *g, unsigned which)
{
    struct agx_kicklat *k = &g->kl;

    agx_kicklat_arm(k);
    k->which = which;
    k->pstate0 = kicklat_pstate(g);
    k->e71c0 = kicklat_e71c(g);
    if (g->fw.res[AGX_FWRES_T1].va != NULL) {
        const uint8_t *pb = (const uint8_t *)g->fw.res[AGX_FWRES_T1].va + g->fw.t1_off[AGX_FWINIT_T1_HW];
        const volatile uint64_t *tl = (const volatile uint64_t *)(pb + AGX_DVFS_PB_T_LAST);

        agx_dcache_clean(g->dev.os, (const void *)tl, sizeof *tl);
        k->tlast = *tl;
        k->tlast_now = agx_now_ticks(g->dev.os);
    }
    k->spin_us = g->kick_spin_us;
    k->once = g->kick_once && which == 2;
    k->gt0 = agx_gtimer(g->dev.os);
    k->kick0 = agx_now_ticks(g->dev.os);
    k->armed = 1;
}

/* drop the AP's copy of the records about to be read: the window (two spans when it wraps), or the whole ring for a full scan */
static void kicklat_cq_inval(struct agx_gpu *g, const volatile uint64_t *cq, uint32_t entries, uint32_t cursor, int full)
{
    const uint8_t *base = (const uint8_t *)cq;
    uint32_t n = AGX_KICKLAT_CQ_WINDOW < entries ? AGX_KICKLAT_CQ_WINDOW : entries, first;

    if (full) {
        agx_dcache_inval(g->dev.os, base, (size_t)entries * 0x40u);
        return;
    }
    cursor %= entries;
    first = entries - cursor < n ? entries - cursor : n;
    agx_dcache_inval(g->dev.os, base + (size_t)cursor * 0x40u, (size_t)first * 0x40u);
    if (first < n)
        agx_dcache_inval(g->dev.os, base, (size_t)(n - first) * 0x40u);
}

/* after the stamp loop: the two CQ records, the states after the job */
static void kicklat_after(struct agx_gpu *g, uint64_t done)
{
    struct agx_kicklat *k = &g->kl;
    const unsigned n = k->which == 2 ? 2u : 1u;

    k->armed = 0;
    k->done = done;
    k->q[0] = g->rnd.kick_q[0];
    k->q[1] = g->rnd.kick_q[1];
    k->ts[0] = g->rnd.last_ta_ts;
    k->ts[1] = g->rnd.last_3d_ts;
    k->pstate1 = kicklat_pstate(g);
    k->e71c1 = kicklat_e71c(g);
    for (unsigned j = 0; j < n; j++) {
        for (int pass = 0; pass < 2 && !(k->found & (1u << j)); pass++) {
            const int full = pass == 1;

            if (full) {
                if (k->full_scans >= AGX_KICKLAT_FULL_SCANS)
                    break;
                k->full_scans++;
            }
            for (unsigned c = 0; c < AGX_FWINIT_KSM_CQS && !(k->found & (1u << j)); c++) {
                const volatile uint64_t *cq = (const volatile uint64_t *)g->ksm.b[AGX_KSM_B_CQ0 + c].va;
                const uint32_t entries = (uint32_t)(g->ksm.b[AGX_KSM_B_CQ0 + c].bytes / 0x40u);

                if (cq == NULL || entries == 0)
                    continue;
                kicklat_cq_inval(g, cq, entries, k->cursor[c], full); /* the KSM block wrote them */
                if (agx_kicklat_cq_find(cq, entries, &k->cursor[c], full, k->q[j], k->ts[j], &k->start[j], &k->end[j], c == 0 ? &k->near_rec0[j] : NULL) >= 0)
                    k->found |= 1u << j;
            }
        }
    }
    k->jobs++;
}

/* the LAT4 record and the JobStamps entry of the job just waited for (PERF.md sections 9 and 13). CHAIN stage 1: a chain of npass passes has ONE wait, so the records of the passes are made here, in order: each pass's
 * own CQ records (queue, kick TS) give its own TA / 3D start and end stamps, which is what tells the next pass's start from this pass's end (kick0 stays the first doorbell: the kick -> start parts of the later passes
 * are not meaningful in a chain, the GPU-side stamps are). npass 0 / 1 = the one record of a plain job */
static void kicklat_finish(struct agx_gpu *g, uint64_t done, unsigned npass)
{
    struct agx_kicklat *k = &g->kl;
    uint64_t ta_last, d3_last;
    struct agx_kicklat kept;

    if (npass <= 1) {
        kicklat_after(g, done);
        agx_kl_busy_add(&g->busy, &g->kl); /* NATIVE-PERF S0: counters only */
        if (g->kick_lat & 2u)
            agx_jobstamp_push(&g->js, &g->kl, g->js_owner); /* PERF.md section 13 */
        return;
    }
    ta_last = g->rnd.last_ta_ts;
    d3_last = g->rnd.last_3d_ts;
    kept = *k; /* the per-job words taken before the first doorbell */
    for (unsigned i = 0; i < npass; i++) {
        g->rnd.last_ta_ts = ta_last - (uint64_t)(npass - 1u - i);
        g->rnd.last_3d_ts = d3_last - (uint64_t)(npass - 1u - i);
        kicklat_after(g, done);
        agx_kl_busy_add(&g->busy, &g->kl); /* NATIVE-PERF S0: counters only */
        if (g->kick_lat & 2u)
            agx_jobstamp_push(&g->js, &g->kl, g->js_owner);
        if (i + 1u < npass) { /* the next pass: this one's stamps roll into prev_*, the chain's kick-side words stay */
            agx_kicklat_arm(k);
            k->kick0 = kept.kick0;
            k->kick1 = kept.kick1;
            k->gt0 = kept.gt0;
            k->pstate0 = kept.pstate0;
            k->e71c0 = kept.e71c0;
            k->spin_us = kept.spin_us;
            k->once = kept.once;
            k->which = 2;
        }
    }
    g->rnd.last_ta_ts = ta_last;
    g->rnd.last_3d_ts = d3_last;
}

/* KickSpinUs: poll the stamps (uncached DRAM words) for up to kick_spin_us after the doorbells. Bounded; a type-6 request of the TA waits at most this long before the
 * normal loop answers it, a fault ends it at once. The stamps are still read by the loop after it, so a hit only removes the sleep and the wake. */
static void kick_spin(struct agx_gpu *g, unsigned which)
{
    agx_os *os = g->dev.os;
    const uint64_t hz = agx_tick_hz(os), t0 = agx_now_ticks(os);
    const uint64_t lim = hz ? (uint64_t)g->kick_spin_us * hz / 1000000u : 0;
    _Bool hit = 0;

    if (lim == 0)
        return;
    for (uint32_t i = 0;; i++) {
        if (agx_rnd_done(&g->ksm, &g->rnd, which)) {
            hit = 1;
            break;
        }
        /* the round count bounds it too: each round stalls >= 1 us, so a clock that does not move cannot make it endless */
        if (agx_faulted(os) || g->dev.sapt_fatal || agx_now_ticks(os) - t0 >= lim || i >= g->kick_spin_us)
            break;
        agx_udelay(os, 1);
    }
    if (hit)
        g->kick_spin_hits++;
    else
        g->kick_spin_miss++;
    g->kl.spin_hit = hit;
}

/* FAULTREC: a GPU page fault of a user context that the firmware does not report (no type-4 event) leaves the job without stamps and the MMU fault record latched (S3HW: Page Invalid, requestor 17,
 * ctx 1; the record was still there 2 s later, at dxgkrnl's TDR). The stamp wait used to sleep until dxgkrnl's timeout (2 s) beat the core's own (3 s), and the level-2 hang recovery then ran twice
 * (ResetEngine + ResetFromTimeout) through the TDR budget. This reads the record the way the hang report does (plain read, no select write: the firmware owns d800 while it runs) and says
 * "attributed" for a record that is valid, differs from the one before the kick (st0 / aw0: a stale record of an earlier fault is not this job's) and names this instance's own context (CTX
 * knob != 0). Context 0, an unset CTX or another context's id are not attributed: today's path. */
static _Bool user_fault_seen(struct agx_gpu *g, uint64_t st0, uint64_t aw0, struct agx_gpu_render_res *res)
{
    const uint64_t base = g->dev.gfx_base;
    struct agx_mmu_fault f;
    uint64_t st, aw;

    if (g->user_fault_off || !agx_gpu_regs_ok(g) || !g->rnd.cfg.set[AGX_RK_CTX] || g->rnd.cfg.v[AGX_RK_CTX] == 0)
        return 0;
    st = agx_rd64(g->dev.os, base + AGX_GFX_OFF_MMU_FAULT_STAT);
    if ((st & 1u) == 0)
        return 0;
    aw = agx_rd64(g->dev.os, base + AGX_GFX_OFF_MMU_FAULT_ADDR);
    if (st == st0 && aw == aw0)
        return 0;
    if (!agx_mmu_fault_decode(st, aw, &f) || f.f22_17 != g->rnd.cfg.v[AGX_RK_CTX])
        return 0;
    res->user_fault = 1;
    res->fault_ctx = f.f22_17;
    res->fault_va = f.addr;
    return 1;
}

/* FAULTREC2: the plain read above only sees the bank d800 happens to name. P200 (SEC, 2026-11-28) showed the record in bank 2 (src 8, requestor 1, ctx 2) and S3HW in bank 7 / 6 (src 0x1c / 0x18, requestor 17,
 * ctx 1); the source word that picks the bank (d800 = (src >> 2 & 0xf) | (src & 3) << 18) is the firmware's, and no type-4 event tells it to us. The GPUDIAG "read only" line was 0 in both runs, so
 * the FAULTREC design's assumption (d800 still names the fault bank) was never evidence. This reads every selector (16 banks x 4 sub), like rec_fault_snap: d800 is written and put back (the only
 * register write; the firmware writes it itself before each of its own reads, which happen only in its type-4 path, and none is pending while no type-4 event has come), d8c0 per selector, d8c8
 * only for a valid record. A record is the job's when it is valid, not the one already looked at (g->fscan_st / fscan_aw, per selector: cleared by a recovery's reset) and its status bits 22:17 are
 * this instance's CTX (CTX != 0). Bounded: 64 x (1 write + 1 read) per scan, a scan every AGX_FSCAN_EVERY steps after AGX_FSCAN_FIRST steps (about 50 ms of 100 us steps), so a job that stamps
 * in time never scans. */
#define AGX_FSCAN_FIRST 500u
#define AGX_FSCAN_EVERY 500u

static _Bool fault_bank_scan(struct agx_gpu *g, struct agx_gpu_render_res *res)
{
    agx_os *os = g->dev.os;
    const uint64_t base = g->dev.gfx_base, d800_was = agx_rd64(os, base + AGX_GFX_OFF_MMU_FAULT_SEL);
    _Bool hit = 0;

    g->fscan_scans++;
    for (uint32_t i = 0; i < AGX_FSCAN_SEL && !hit; i++) {
        const uint64_t sel = (uint64_t)(i & 15u) | (uint64_t)(i >> 4) << 18;
        struct agx_mmu_fault f;
        uint64_t st, aw;

        agx_wr64(os, base + AGX_GFX_OFF_MMU_FAULT_SEL, sel);
        st = agx_rd64(os, base + AGX_GFX_OFF_MMU_FAULT_STAT);
        if ((st & 1u) == 0) {
            g->fscan_st[i] = g->fscan_aw[i] = 0;
            continue;
        }
        aw = agx_rd64(os, base + AGX_GFX_OFF_MMU_FAULT_ADDR);
        if (st == g->fscan_st[i] && aw == g->fscan_aw[i])
            continue;
        g->fscan_st[i] = st;
        g->fscan_aw[i] = aw;
        if (agx_mmu_fault_decode(st, aw, &f) && f.f22_17 == g->rnd.cfg.v[AGX_RK_CTX]) {
            res->user_fault = 1;
            res->fault_ctx = f.f22_17;
            res->fault_va = f.addr;
            hit = 1;
        }
    }
    agx_wr64(os, base + AGX_GFX_OFF_MMU_FAULT_SEL, d800_was);
    if (hit)
        g->fscan_hits++;
    return hit;
}

/* RFaultAttr (SECS6-DESIGN 4.4): FAULTREC3's C exit stopped the wait on the firmware's own fault stop, but the render path never attributed it (the compute LOST path does: agx_gpu_submit.c): the
 * faulting process was not killed and could fault again and again. Read the MMU record now (the firmware spins for our ack at REC_ST 1: the preconditions of rec_fault_snap) and, when it names this
 * job's own user context, set user_fault: submit_passes tests that before fault_stop, so the existing FAULTREC branch latches, logs and the glue kills and refuses the process. */
void agx_gpu_render_fault_attr(struct agx_gpu *g, struct agx_gpu_render_res *res, uint32_t taken_before)
{
    struct agx_mmu_fault m = {0};
    const uint32_t ctx = (uint32_t)g->rnd.cfg.v[AGX_RK_CTX];
    const _Bool fresh = g->fsnap.valid && g->fsnap.taken != taken_before;
    const _Bool dec = fresh && agx_mmu_fault_decode(g->fsnap.st, g->fsnap.aw, &m);
    const _Bool attributed = dec && !g->user_fault_off && g->s6.rfa_ok && g->rnd.cfg.set[AGX_RK_CTX] && ctx != 0 && m.f22_17 == ctx; /* SECNEXT: rfa_ok = a named process that is not dwm.exe */

    if (attributed) {
        res->user_fault = 1;
        res->fault_ctx = m.f22_17;
        res->fault_va = m.addr;
        g->s6.rfsattr_hits++;
    }
    agx_log(g->dev.os, "agx: RWAIT: fault-stop attributed %u (snap fresh %u ctx %u va 0x%llx st 0x%llx) user_fault_off %u rfa_ok %u\n", (unsigned)attributed, (unsigned)fresh, dec ? (unsigned)m.f22_17 : 0u,
            dec ? (unsigned long long)m.addr : 0ull, fresh ? (unsigned long long)g->fsnap.st : 0ull, (unsigned)g->user_fault_off, (unsigned)g->s6.rfa_ok);
}

static void rfault_attr(struct agx_gpu *g, struct agx_gpu_render_res *res)
{
    const uint32_t t0 = g->fsnap.taken;

    agx_gpu_fault_snap_now(g);
    agx_gpu_render_fault_attr(g, res, t0);
}

static enum agx_gpu_render_outcome render_collect(struct agx_gpu *g, const struct agx_gpu_render_params *p, uint32_t ms, const struct agx_gpu_render_hooks *h, struct agx_gpu_render_res *res, uint64_t fst0, uint64_t faw0);

enum agx_gpu_render_outcome agx_gpu_render_run(struct agx_gpu *g, const struct agx_gpu_render_params *p, uint32_t ms, const struct agx_gpu_render_hooks *h,
                                               struct agx_gpu_render_res *res)
{
    const unsigned which = p->which;
    uint8_t saved[2];
    agx_status st;
    uint64_t fst0 = 0, faw0 = 0;

    res->send_st = AGX_OK;
    res->user_fault = 0;
    res->fault_ctx = 0;
    res->fault_va = 0;
    res->fault_stop = 0;
    res->steps = res->events = res->faults0 = 0;
    res->stamps[0] = res->stamps[1] = res->stamps[2] = res->stamps[3] = 0;
    res->done = 0;
    if (!g->rnd.allocated || !g->rnd.queues)
        return AGX_GPU_RENDER_NOT_READY;
    saved[0] = g->rnd.cfg.set[AGX_RK_SKIP_TA];
    saved[1] = g->rnd.cfg.set[AGX_RK_SKIP_3D];
    if (p->force_run) { /* stage C: both jobs run unless the knob was set by hand */
        if (!saved[0])
            (void)agx_rnd_cfg_set(&g->rnd.cfg, AGX_RK_SKIP_TA, 0);
        if (!saved[1])
            (void)agx_rnd_cfg_set(&g->rnd.cfg, AGX_RK_SKIP_3D, 0);
    }
    if (h != NULL && h->staged != NULL)
        h->staged(h->ctx);
    res->kp = agx_now_ticks(g->dev.os);
    g->ksm.uma_bind = g->uma_bind;
    if (g->uma_trace)
        agx_gpu_uma_trace(g, "before");
    st = agx_rnd_prepare(&g->dev, &g->ksm, &g->rnd, which, 0x5a5a1000u + 2 * p->n);
    res->faults0 = g->fwr.faults;
    if (agx_gpu_regs_ok(g)) { /* the record as it is before this job (FAULTREC: only a different one is the job's) */
        fst0 = agx_rd64(g->dev.os, g->dev.gfx_base + AGX_GFX_OFF_MMU_FAULT_STAT);
        faw0 = agx_rd64(g->dev.os, g->dev.gfx_base + AGX_GFX_OFF_MMU_FAULT_ADDR);
    }
    res->t4_steps = 0;
    res->k0 = agx_now_ticks(g->dev.os);
    if (st == AGX_OK) {
        agx_gpu_s6_before(g, 'r', (uint32_t)g->rnd.cfg.v[AGX_RK_CTX], p->n); /* SECS6: UmaGuard + PSnap, no-ops with the knobs at 0 */
        if (h != NULL && h->before_kick != NULL)
            h->before_kick(h->ctx);
        g->rnd.kick_once = g->kick_once;
        if (g->kick_lat & 3u)
            kicklat_before(g, which);
        st = agx_rnd_kick(&g->dev, &g->rnd, which, 0x5a5a1000u + 2 * p->n);
        if (g->kick_lat & 3u)
            g->kl.kick1 = agx_now_ticks(g->dev.os);
    }
    g->rnd.cfg.set[AGX_RK_SKIP_TA] = saved[0];
    g->rnd.cfg.set[AGX_RK_SKIP_3D] = saved[1];
    res->send_st = st;
    if (st != AGX_OK) {
        g->kl.armed = 0;
        return AGX_GPU_RENDER_NOT_SENT;
    }
    return render_collect(g, p, ms, h, res, fst0, faw0);
}

/* the wait half of agx_gpu_render_run (moved, not changed): the stamp loop for p->which on the instance that is g->rnd, the T4 wait, the stamps. CHAIN stage 1 runs it once after the kicks of a whole chain */
static enum agx_gpu_render_outcome render_collect(struct agx_gpu *g, const struct agx_gpu_render_params *p, uint32_t ms, const struct agx_gpu_render_hooks *h, struct agx_gpu_render_res *res, uint64_t fst0, uint64_t faw0)
{
    const unsigned which = p->which;
    uint32_t t, local_seen = 0, *seen = p->ev6_seen != NULL ? p->ev6_seen : &local_seen;
    uint32_t *drained = h != NULL ? h->drained : NULL;
    struct agx_nap nap;

    if (g->kick_spin_us)
        kick_spin(g, which);
    agx_gpu_nap_begin(g, &nap);
    for (t = 0; agx_gpu_nap_left(g, t, res->k0, ms * 10u, 100) && !agx_faulted(g->dev.os) && !g->dev.sapt_fatal && !agx_rnd_done(&g->ksm, &g->rnd, which); t++) { /* 100 us steps (mode 1: sleep on the wake event, same budget in ticks): a 1 ms step added up to 1 ms to every job */
        uint32_t e = 0;

        (void)agx_gpu_poll_rtkit(g, &e);
        res->events += e;
        if (g->rings) {
            unsigned d = agx_gpu_drain_both(g);

            if (drained != NULL)
                *drained += d;
        }
        render_service_event6(g, p, h, seen);
        if (h != NULL && h->on_poll != NULL)
            h->on_poll(h->ctx, t, res->faults0);
        if (agx_gpu_nap_on(g) && agx_rnd_done(&g->ksm, &g->rnd, which))
            break;
        if (!agx_rnd_done(&g->ksm, &g->rnd, which) && g->fwr.faults == res->faults0 && user_fault_seen(g, fst0, faw0, res))
            break; /* FAULTREC: a fault of this job's own user context, no stamps to wait for */
        if (t >= AGX_FSCAN_FIRST && (t - AGX_FSCAN_FIRST) % AGX_FSCAN_EVERY == 0 && !g->fscan_off && !g->user_fault_off && agx_gpu_regs_ok(g) && g->rnd.cfg.set[AGX_RK_CTX] && g->rnd.cfg.v[AGX_RK_CTX] != 0 &&
            !agx_rnd_done(&g->ksm, &g->rnd, which) && g->fwr.faults == res->faults0 && fault_bank_scan(g, res))
            break; /* FAULTREC2: the same, found in a bank d800 did not name */
        if (!g->fr3_off && g->fwr.faults != res->faults0 && g->rnd.cfg.set[AGX_RK_CTX] && g->rnd.cfg.v[AGX_RK_CTX] != 0 && !agx_rnd_done(&g->ksm, &g->rnd, which) &&
            agx_gpu_rec_u32(g, AGX_GPU_REC_ST) == 1) {
            res->fault_stop = 1;
            if (g->s6.rfault_attr)
                rfault_attr(g, res);
            break; /* FAULTREC3: a type-4 event and the firmware has stopped itself: the job cannot stamp any more (the compute wait ends the same way) */
        }
        agx_gpu_nap(g, &nap, 1000000u, 100);
    }
    agx_gpu_nap_end(g, &nap, agx_rnd_done(&g->ksm, &g->rnd, which));
    res->k1 = agx_now_ticks(g->dev.os);
    if (!agx_rnd_done(&g->ksm, &g->rnd, which)) { /* FAULTREC3 L4: a render wait that did not stamp says why, so the next failure answers the FAULTREC / FAULTREC2 questions on the spot */
        const uint64_t hz = agx_tick_hz(g->dev.os);
        const int t4us = g->fwr.faults != res->faults0 && hz != 0 && g->fwr.t4_ticks >= res->k0 ? (int)((g->fwr.t4_ticks - res->k0) * 1000000u / hz) : -1;

        agx_log(g->dev.os, "agx: RWAIT: slot %u ctx-knob %u (set %u) user_fault_off %u fscan_off %u scans %u hits %u plain-before 0x%llx type4 at %d us REC_ST %u end=%s kick->end %u us\n", which,
                (unsigned)g->rnd.cfg.v[AGX_RK_CTX], (unsigned)g->rnd.cfg.set[AGX_RK_CTX], (unsigned)g->user_fault_off, (unsigned)g->fscan_off, g->fscan_scans, g->fscan_hits, (unsigned long long)fst0, t4us,
                (unsigned)agx_gpu_rec_u32(g, AGX_GPU_REC_ST), res->fault_stop ? "fault-stop" : (res->user_fault ? "user-fault" : "budget"), hz != 0 ? (unsigned)((res->k1 - res->k0) * 1000000u / hz) : 0u);
    }
    if (g->uma_trace)
        agx_gpu_uma_trace(g, "after");
    agx_gpu_s6_after(g, 'r', (uint32_t)g->rnd.cfg.v[AGX_RK_CTX], p->n);
    if (g->kick_lat & 3u)
        kicklat_finish(g, res->k1, p->chain_n);
    if (g->rings) {
        unsigned d = agx_gpu_drain_both(g);

        if (drained != NULL)
            *drained += d;
    }
    if (h != NULL && h->on_poll != NULL)
        h->on_poll(h->ctx, t, res->faults0);
    agx_gpu_nap_begin(g, &nap);
    for (uint32_t w = 0; agx_rnd_done(&g->ksm, &g->rnd, which) && w < p->t4_wait && g->fwr.faults == res->faults0 && !agx_faulted(g->dev.os) && !g->dev.sapt_fatal; w++) {
        uint32_t e = 0; /* T4_WAIT: keep draining after the stamps until the firmware's type-4 shows up, to order it against them */

        (void)agx_gpu_poll_rtkit(g, &e);
        res->events += e;
        if (g->rings) {
            unsigned d = agx_gpu_drain_both(g);

            if (drained != NULL)
                *drained += d;
        }
        if (h != NULL && h->on_poll != NULL)
            h->on_poll(h->ctx, t + w + 1, res->faults0);
        if (g->fwr.faults == res->faults0)
            agx_gpu_nap(g, &nap, 1000, 1000); /* a type-4 raises the mailbox word too: wake on it, never sleep past the 1 ms step */
        res->t4_steps = w + 1;
    }
    agx_gpu_nap_end(g, &nap, g->fwr.faults != res->faults0);
    res->k2 = agx_now_ticks(g->dev.os);
    agx_fwring_take_stamps(&g->fwr, res->stamps);
    res->steps = t;
    res->done = agx_rnd_done(&g->ksm, &g->rnd, which);
    return AGX_GPU_RENDER_DONE;
}

int agx_gpu_render_after_type4(struct agx_gpu *g, uint32_t faults0, const struct agx_gpu_render_params *p, const struct agx_gpu_render_hooks *h)
{
    uint32_t state;

    if (g->fwr.faults == faults0)
        return 0;
    state = agx_gpu_rec_u32(g, AGX_GPU_REC_ST);
    if (h != NULL && h->on_type4 != NULL)
        h->on_type4(h->ctx, g->fwr.faults - faults0, state);
    if (p->rec_after && agx_gpu_rec_u32(g, AGX_GPU_REC_ST) == 1) {
        int rc = agx_gpu_recover(g, AGX_GPU_RECOVER_LEVEL, AGX_GPU_REC_AFTER_MS, h != NULL ? h->recover : NULL); /* SECRF F1: below dxgkrnl's 2 s */

        if (h != NULL && h->on_rec_after != NULL)
            h->on_rec_after(h->ctx, rc);
    }
    return 1;
}

/* ---- the shared tail of a driver render job (moved out of agx_gpu_light_render so that agx_gpu_submit_render runs the same code) ---- */

static void job_rec_after(void *ctx, int rc)
{
    ((struct agx_gpu_job_res *)ctx)->rec_after = rc;
}

void agx_gpu_render_job(struct agx_gpu *g, uint32_t job_n, uint32_t ms, const struct agx_gpu_render_hooks *run_hooks, struct agx_gpu_job_res *res)
{
    struct agx_gpu_render_params p;
    struct agx_gpu_render_res rr;
    struct agx_gpu_render_hooks h = {0};
    uint32_t ev6_seen;

    res->done = 0;
    res->steps = res->faults = res->new_faults = 0;
    res->user_fault = 0;
    res->fault_ctx = 0;
    res->fault_va = 0;
    res->fault_stop = 0;
    res->selfstop = 0;
    res->rec_after = -1;
    res->send_st = AGX_OK;
    res->sent = 0;
    res->s2_54 = res->s1_70 = 0;
    agx_gpu_render_params_default(g, 2, &p);
    /* the type-6 events counted so far belong to earlier work (a render job before this one): answer only those that arrive during this job. Without a counter of its own the
     * run would start at 0 and re-answer every event since the bind (F7 of the review) */
    ev6_seen = g->fwr.memreqs;
    p.ev6_seen = &ev6_seen;
    p.force_run = 1;
    p.n = job_n;
    /* 028: the driver does not wait for the type-4 event after the stamps unless the knob was set by hand. Hardware (LAT lines, M2-PREP 34): all 100 jobs of frames100 sat the full default 50 ms in this loop
     * with no type-4 event (new_faults 0, rec_after -1): the wait was 50 of the 62-78 ms per submission. A type-4 that does arrive later is drained by the poll DPC and counted in g->fwr.faults. */
    if (!g->rnd.cfg.set[AGX_RK_T4_WAIT])
        p.t4_wait = 0;
    if (agx_gpu_render_run(g, &p, ms, run_hooks, &rr) != AGX_GPU_RENDER_DONE) {
        res->send_st = rr.send_st != AGX_OK ? rr.send_st : AGX_EPOLICY;
        agx_rnd_rtm_dirty(&g->rnd); /* RTMCAP review: prepared (RTM zeroed and recorded) but not sent, or sent half way: the next prepare zeroes again (RtmZeroPass 0; a no-op for the default) */
        return;
    }
    res->sent = 1;
    res->done = rr.done;
    res->steps = rr.steps;
    res->t4_steps = rr.t4_steps;
    res->k0 = rr.k0;
    res->kp = rr.kp;
    res->k1 = rr.k1;
    res->k2 = rr.k2;
    res->user_fault = rr.user_fault && !rr.done;
    res->fault_ctx = rr.fault_ctx;
    res->fault_va = rr.fault_va;
    res->fault_stop = rr.fault_stop && !rr.done;
    res->faults = g->fwr.faults;
    res->new_faults = g->fwr.faults - rr.faults0;
    /* KMDLATCH K2: the stamps won the race against the firmware's type-4 (the wait loop above breaks on REC_ST 1 only while the job is not done): one read of REC_ST, no polling on the hot path */
    res->selfstop = !g->selfstop_off && rr.done && res->new_faults == 0 && agx_gpu_rec_u32(g, AGX_GPU_REC_ST) == 1;
    res->s2_54 = res->s1_70 = 0;
    if (g->rnd.b[AGX_RB_PMS].va != NULL) { /* before the tail: a recovery in it (level 2) may clear the indicators (F5 of review 2) */
        const volatile uint32_t *w2 = (const volatile uint32_t *)((const uint8_t *)g->rnd.b[AGX_RB_PMS].va + AGX_RND_PM_S2 + 0x54);
        const volatile uint32_t *w1 = (const volatile uint32_t *)((const uint8_t *)g->rnd.b[AGX_RB_PMS].va + AGX_RND_PM_S1 + 0x70);

        agx_dcache_inval(g->dev.os, (const void *)w2, sizeof *w2); /* the firmware wrote them */
        agx_dcache_inval(g->dev.os, (const void *)w1, sizeof *w1);
        res->s2_54 = *w2;
        res->s1_70 = *w1;
    }
    if (!rr.done || res->s1_70 != 0 || res->s2_54 != 0 || res->new_faults != 0 || rr.user_fault || rr.fault_stop || res->selfstop)
        agx_rnd_rtm_dirty(&g->rnd); /* RTMCAP review: every caller of a job (submit_passes and the first-light / monitor render), not only the submit path: a job that did not end cleanly forgets the RTM zeroing */
    h.on_rec_after = job_rec_after;
    h.ctx = res;
    res->k3 = agx_now_ticks(g->dev.os);
    (void)agx_gpu_render_after_type4(g, rr.faults0, &p, &h); /* #1121: a completed render leaves the firmware stopped (state 1); REC_AFTER acks it */
}

/* ---- CHAIN stage 1: the kicks of a chain and its one wait ---- */
void agx_gpu_chain_begin(struct agx_gpu *g, struct agx_gpu_chain *c, const struct agx_gpu_render_hooks *run_hooks)
{
    uint8_t *z = (uint8_t *)c;

    for (size_t i = 0; i < sizeof *c; i++)
        z[i] = 0;
    if (run_hooks != NULL)
        c->h = *run_hooks;
    agx_gpu_render_params_default(g, 2, &c->p);
    c->ev6_seen = g->fwr.memreqs; /* only the requests that arrive during this chain (as agx_gpu_render_job) */
    c->p.ev6_seen = &c->ev6_seen;
    c->p.force_run = 1;
    if (!g->rnd.cfg.set[AGX_RK_T4_WAIT]) /* 028: no wait for the type-4 after the stamps unless the knob was set by hand */
        c->p.t4_wait = 0;
}

agx_status agx_gpu_chain_kick(struct agx_gpu *g, struct agx_gpu_chain *c, uint32_t job_n, unsigned slot)
{
    const _Bool first = c->kicked == 0;
    uint8_t saved[2];
    agx_status st;

    if (!g->rnd.allocated || !g->rnd.queues || g->rnd.chain.n < 2 || slot >= g->rnd.chain.n)
        return AGX_EPOLICY;
    saved[0] = g->rnd.cfg.set[AGX_RK_SKIP_TA];
    saved[1] = g->rnd.cfg.set[AGX_RK_SKIP_3D];
    if (!saved[0])
        (void)agx_rnd_cfg_set(&g->rnd.cfg, AGX_RK_SKIP_TA, 0);
    if (!saved[1])
        (void)agx_rnd_cfg_set(&g->rnd.cfg, AGX_RK_SKIP_3D, 0);
    if (first)
        c->rr.kp = agx_now_ticks(g->dev.os);
    g->ksm.uma_bind = g->uma_bind;
    if (first && g->uma_trace)
        agx_gpu_uma_trace(g, "before");
    c->p.n = job_n;
    if (g->chain_rep_fault != 0 && slot + 1u == g->chain_rep_fault) { /* CHAIN T3f TEST knob (ChainReplayFault K, one shot, default 0): the TA of pass K fetches its VDM stream from the slot's own PMS page, which the user context does not map: a user-context fault inside pass K of the chain */
        const struct agx_ksm_buf *pms = agx_rnd_slot_buf_of(&g->rnd, slot, AGX_RB_PMS);
        const uint8_t had = g->rnd.cfg.set[AGX_RK_U0];
        const uint64_t u0 = g->rnd.cfg.v[AGX_RK_U0];

        if (pms != NULL && pms->gpu != 0 && had) {
            (void)agx_rnd_cfg_set(&g->rnd.cfg, AGX_RK_U0, pms->gpu);
            agx_log(g->dev.os, "agx: chain: ChainReplayFault: pass %u of this chain gets the VDM stream VA 0x%llx (its PMS page, unmapped for the user context; was 0x%llx): the test fault (one shot)\n", slot + 1u, (unsigned long long)pms->gpu, (unsigned long long)u0);
            g->chain_rep_fault = 0;
            st = agx_rnd_prepare_slot(&g->dev, &g->ksm, &g->rnd, 2, 0x5a5a1000u + 2 * job_n, slot);
            (void)agx_rnd_cfg_set(&g->rnd.cfg, AGX_RK_U0, u0);
            goto prepared;
        }
    }
    st = agx_rnd_prepare_slot(&g->dev, &g->ksm, &g->rnd, 2, 0x5a5a1000u + 2 * job_n, slot);
prepared:
    if (first) {
        c->rr.faults0 = g->fwr.faults;
        if (agx_gpu_regs_ok(g)) {
            c->fst0 = agx_rd64(g->dev.os, g->dev.gfx_base + AGX_GFX_OFF_MMU_FAULT_STAT);
            c->faw0 = agx_rd64(g->dev.os, g->dev.gfx_base + AGX_GFX_OFF_MMU_FAULT_ADDR);
        }
        c->rr.t4_steps = 0;
        c->rr.k0 = agx_now_ticks(g->dev.os);
    }
    if (st == AGX_OK) {
        if (first)
            agx_gpu_s6_before(g, 'r', (uint32_t)g->rnd.cfg.v[AGX_RK_CTX], job_n); /* SECS6: UmaGuard + PSnap, no-ops with the knobs at 0 */
        g->rnd.kick_once = g->kick_once;
        if (first && (g->kick_lat & 3u))
            kicklat_before(g, 2);
        st = agx_rnd_kick(&g->dev, &g->rnd, 2, 0x5a5a1000u + 2 * job_n);
        if (first && (g->kick_lat & 3u))
            g->kl.kick1 = agx_now_ticks(g->dev.os);
    }
    g->rnd.cfg.set[AGX_RK_SKIP_TA] = saved[0];
    g->rnd.cfg.set[AGX_RK_SKIP_3D] = saved[1];
    if (st != AGX_OK) {
        if (first)
            g->kl.armed = 0;
        return st;
    }
    agx_rnd_chain_kicked(&g->rnd, slot);
    c->kicked++;
    return AGX_OK;
}

_Bool agx_gpu_chain_reached(const struct agx_gpu *g, unsigned slot)
{
    const struct agx_rnd *r = &g->rnd;

    if (r->chain.n < 2 || slot >= r->chain.n || r->chain.s[slot].val_3d == 0 || !g->ksm.b[AGX_KSM_B_STAMP].va)
        return 0;
    return (int32_t)((const volatile uint32_t *)g->ksm.b[AGX_KSM_B_STAMP].va)[knobv_q3d(r)] - (int32_t)r->chain.s[slot].val_3d >= 0;
}

void agx_gpu_chain_wait(struct agx_gpu *g, struct agx_gpu_chain *c, uint32_t ms, struct agx_gpu_job_res *res)
{
    struct agx_gpu_render_hooks h = {0};
    struct agx_gpu_render_params p = c->p;

    res->done = 0;
    res->steps = res->faults = res->new_faults = 0;
    res->user_fault = 0;
    res->fault_ctx = 0;
    res->fault_va = 0;
    res->fault_stop = 0;
    res->selfstop = 0;
    res->rec_after = -1;
    res->send_st = AGX_OK;
    res->sent = 0;
    res->s2_54 = res->s1_70 = 0;
    if (c->kicked == 0)
        return;
    agx_rnd_slot_select(&g->rnd, 0); /* the wait, the stamps and the fault reads are the instance's; event 6 selects the slot it names */
    p.which = 2;
    p.chain_n = c->kicked;
    if (render_collect(g, &p, ms, &c->h, &c->rr, c->fst0, c->faw0) != AGX_GPU_RENDER_DONE) {
        res->send_st = AGX_EPOLICY;
        return;
    }
    res->sent = 1;
    res->done = c->rr.done;
    res->steps = c->rr.steps;
    res->t4_steps = c->rr.t4_steps;
    res->k0 = c->rr.k0;
    res->kp = c->rr.kp;
    res->k1 = c->rr.k1;
    res->k2 = c->rr.k2;
    res->user_fault = c->rr.user_fault && !c->rr.done;
    res->fault_ctx = c->rr.fault_ctx;
    res->fault_va = c->rr.fault_va;
    res->fault_stop = c->rr.fault_stop && !c->rr.done;
    res->faults = g->fwr.faults;
    res->new_faults = g->fwr.faults - c->rr.faults0;
    /* KMDLATCH K2: ONE read of REC_ST for the whole chain, after the last stamps */
    res->selfstop = !g->selfstop_off && c->rr.done && res->new_faults == 0 && agx_gpu_rec_u32(g, AGX_GPU_REC_ST) == 1;
    for (unsigned s = 0; s < c->kicked; s++) { /* every kicked slot's indicators, before the tail: a recovery in it (level 2) may clear them */
        const struct agx_ksm_buf *pms = agx_rnd_slot_buf_of(&g->rnd, s, AGX_RB_PMS);

        c->s1[s] = c->s2[s] = 0;
        if (pms != NULL && pms->va != NULL) {
            const volatile uint32_t *w2 = (const volatile uint32_t *)((const uint8_t *)pms->va + AGX_RND_PM_S2 + 0x54);
            const volatile uint32_t *w1 = (const volatile uint32_t *)((const uint8_t *)pms->va + AGX_RND_PM_S1 + 0x70);

            agx_dcache_inval(g->dev.os, (const void *)w2, sizeof *w2);
            agx_dcache_inval(g->dev.os, (const void *)w1, sizeof *w1);
            c->s2[s] = *w2;
            c->s1[s] = *w1;
        }
        res->s2_54 += c->s2[s];
        res->s1_70 += c->s1[s];
    }
    h.on_rec_after = job_rec_after;
    h.ctx = res;
    res->k3 = agx_now_ticks(g->dev.os);
    (void)agx_gpu_render_after_type4(g, c->rr.faults0, &p, &h); /* #1121: REC_AFTER acks a stopped firmware, once for the chain */
}

enum agx_gpu_prec agx_gpu_partial_recover(struct agx_gpu *g, uint32_t s1_70, const struct agx_gpu_prec_hooks *h)
{
    int rc;

    if (s1_70 == 0)
        return AGX_PREC_NONE;
    if (agx_gpu_rec_u32(g, AGX_GPU_REC_ST) != 0) {
        if (h != NULL && h->busy != NULL)
            h->busy(h->ctx, s1_70, agx_gpu_rec_u32(g, AGX_GPU_REC_ST));
        else
            agx_log(g->dev.os, "agx: partial-render recovery NOT run: %u partial render(s) but the recovery handshake state is %u, not 0\n", (unsigned)s1_70,
                    (unsigned)agx_gpu_rec_u32(g, AGX_GPU_REC_ST));
        return AGX_PREC_BUSY;
    }
    if (h != NULL && h->before != NULL)
        h->before(h->ctx);
    rc = agx_gpu_recover(g, 1, AGX_GPU_RECOVER_MS, h != NULL ? h->recover : NULL);
    g->partial_rec_n += rc == 0;
    if (h != NULL && h->after != NULL)
        h->after(h->ctx, s1_70, rc);
    else
        agx_log(g->dev.os, "agx: partial-render recovery: the job had %u partial render(s) (S1 +0x70): recover level 1 %s (%u so far in this boot)\n", (unsigned)s1_70, rc == 0 ? "COMPLETE" : "FAILED",
                (unsigned)g->partial_rec_n);
    return rc == 0 ? AGX_PREC_DONE : AGX_PREC_FAILED;
}

/* ---- U1: one render instance per submitter (struct agx_gpu_rctx, agx_gpu.h) ---- */

static void rctx_xchg(void *a, void *b, size_t n)
{
    uint8_t t[64], *x = a, *y = b;

    while (n) {
        const size_t c = n < sizeof t ? n : sizeof t;

        for (size_t i = 0; i < c; i++) {
            t[i] = x[i];
            x[i] = y[i];
            y[i] = t[i];
        }
        x += c;
        y += c;
        n -= c;
    }
}

void agx_gpu_rctx_enter(struct agx_gpu *g, struct agx_gpu_rctx *rc)
{
    rctx_xchg(&g->rnd, &rc->rnd, sizeof g->rnd);
}

void agx_gpu_rctx_leave(struct agx_gpu *g, struct agx_gpu_rctx *rc)
{
    rctx_xchg(&g->rnd, &rc->rnd, sizeof g->rnd);
}

agx_status agx_gpu_ctx_remove(struct agx_gpu *g, uint32_t id)
{
    agx_status st;

    if (id == 0 || id > AGX_GPU_UCTX_N)
        return AGX_EINVAL;
    st = agx_uat_ctx_remove(&g->dev, &g->uctx[id - 1].uat, id, AGX_UAT_INV_CPU, 0, g->dev.os->tlbi_asid);
    if (st != AGX_OK)
        return st;
    {
        uint8_t *z = (uint8_t *)&g->uctx[id - 1];

        for (size_t i = 0; i < sizeof g->uctx[id - 1]; i++)
            z[i] = 0;
    }
    g->ctx_att &= ~(1ull << id);
    return AGX_OK;
}

/* the context step of agx_gpu_rctx_create: what the monitor's agx_fwboot_ctxcfg(ctx | 1 << 12) did (mirror 1, invalidate 0, flags 0, OUT mapped), with the host's lines as hook events */
static agx_status rctx_ctx(struct agx_gpu *g, unsigned ctx, const struct agx_gpu_rctx_hooks *h)
{
    agx_status st;
    uint64_t rec[2] = {0, 0};

    if (!g->ready || !g->ksm_on)
        return AGX_EPOLICY;
    if (!agx_gpu_ctx_usable(g, ctx)) {
        if (h != NULL && h->on_ctx != NULL)
            h->on_ctx(h->ctx, ctx, AGX_RCTX_CTX_REFUSED, AGX_EINVAL, rec);
        return AGX_EINVAL;
    }
    if (!agx_gpu_ctx_ready(g, ctx)) {
        st = agx_gpu_ctx_create(g, ctx, 1, 0);
        if (h != NULL && h->on_ctx != NULL)
            h->on_ctx(h->ctx, ctx, AGX_RCTX_CTX_CREATED, st, rec);
        if (st != AGX_OK)
            return st;
        st = agx_gpu_ctx_install(g, ctx, 0, 0, rec);
        if (st == AGX_EUNRESOLVED) {
            /* 009: the record is one of an earlier driver instance or of a context whose release could not park it (no CPU TLB invalidate by ASID under Windows): nobody uses it any more (the scheduler is ours and
             * has no job of it), so the SPTM remove sequence runs (valid bits cleared) and the register invalidate follows, then the install; without it every CreateContext after a driver reload fails (M2-PREP 28) */
            st = agx_gpu_ctx_install(g, ctx, AGX_UAT_INV_REG | AGX_UAT_INV_REPLACE, 0, rec);
        }
        if (h != NULL && h->on_ctx != NULL)
            h->on_ctx(h->ctx, ctx, AGX_RCTX_CTX_INSTALLED, st, rec);
        if (st != AGX_OK)
            return st;
    } else if (h != NULL && h->on_ctx != NULL)
        h->on_ctx(h->ctx, ctx, AGX_RCTX_CTX_EXISTS, AGX_OK, rec);
    if (h != NULL && h->on_ctx != NULL)
        h->on_ctx(h->ctx, ctx, AGX_RCTX_CTX_READY, AGX_OK, rec);
    return AGX_OK;
}

int agx_gpu_rctx_reconcile(struct agx_gpu *g, struct agx_gpu_rctx *rc, const char *why)
{
    uint32_t old = 0;
    int n, k;

    if (g == NULL || rc == NULL || rc->ctx == 0 || rc->ctx > AGX_GPU_UCTX_N)
        return -1;
    rc->rnd.user_off = g->render_user_off & AGX_RND_USER_OFF_VALID;
    n = agx_rnd_reconcile(&g->dev, &g->mm, &rc->rnd, rc->ctx, &old);
    k = agx_ksm_uctx_reconcile(&g->dev, &g->ksm, &g->uctx[rc->ctx - 1], rc->ctx, g->ksm_user_off);
    agx_rnd_log_masks(&g->dev, &rc->rnd, rc->slot, rc->ctx, why, old);
    if (n < 0 || k < 0)
        return -1;
    if (n + k != 0)
        agx_log(g->dev.os, "agx: render slot %u ctx %u reconciled (%s): %d render buffer(s) and %d KSM buffer(s) changed in the user context, ctx invalidated; KsmUserOff 0x%x\n", rc->slot, rc->ctx, why, n, k,
                (unsigned)(g->ksm_user_off & AGX_KSM_USER_OFF_VALID));
    return n + k;
}

/* the knobs of an instance of `slot` in context `ctx` (step 2 of the create): the operator's verdict / prefill knobs of `inherit`, the SKIP defaults, the slot's context / queue pair / HW-buffer ID, the policy */
static void rctx_knobs(struct agx_rnd_cfg *cfg, unsigned slot, unsigned ctx, const struct agx_rnd_cfg *inherit, const struct agx_gpu_render_policy *pol)
{
    static const unsigned keep[] = {AGX_RK_RT_SENTINEL, AGX_RK_CLEAR_RGBA, AGX_RK_RPL_TAG, AGX_RK_SKIP_TA, AGX_RK_SKIP_3D};

    /* hw f10-2..5: the instance must run its job, not skip it. The kick entry's word 0 bits 1:0 come from the knobs SKIP_TA / SKIP_3D, default 2 = "prepared but skipped": the firmware then
     * completes the entry, writes its stamp and runs nothing (#1366). The single-instance run (stage C) sets both to 0 unless the operator set them; so do the instances. The operator's
     * verdict / prefill knobs (RT_SENTINEL 0 for the set-6 verdict) are inherited. */
    if (inherit != NULL)
        for (unsigned i = 0; i < sizeof keep / sizeof keep[0]; i++)
            if (inherit->set[keep[i]])
                (void)agx_rnd_cfg_set(cfg, keep[i], inherit->v[keep[i]]);
    if (!cfg->set[AGX_RK_SKIP_TA])
        (void)agx_rnd_cfg_set(cfg, AGX_RK_SKIP_TA, 0);
    if (!cfg->set[AGX_RK_SKIP_3D])
        (void)agx_rnd_cfg_set(cfg, AGX_RK_SKIP_3D, 0);
    (void)agx_rnd_cfg_set(cfg, AGX_RK_CTX, ctx);
    (void)agx_rnd_cfg_set(cfg, AGX_RK_Q_TA, 3u + 2u * slot);
    (void)agx_rnd_cfg_set(cfg, AGX_RK_Q_3D, 4u + 2u * slot);
    (void)agx_rnd_cfg_set(cfg, AGX_RK_PM_PAGES, 1u + slot);
    if (pol != NULL) /* the driver's heap policy (agx_gpu_render_policy_driver, agx_gpu.h): the growth service on, a heap with headroom. Not inherited from the operator's knobs: the heap is allocated below */
        agx_gpu_render_policy_apply_create(cfg, pol);
}

/* the create of a PARKED slot (agx_gpu_rctx_destroy): the same slot and context, knobs that give the buffer sizes the instance was allocated with; the record is written again, nothing is allocated */
static agx_status rctx_reuse(struct agx_gpu *g, struct agx_gpu_rctx *rc, unsigned slot, unsigned ctx, const struct agx_rnd_cfg *inherit, uint32_t ms, const struct agx_gpu_rctx_hooks *h,
                             struct agx_gpu_rctx_res *res, const struct agx_gpu_render_policy *pol)
{
    struct agx_rnd_cfg cfg;
    uint64_t rec[2] = {0, 0};
    agx_status st;

    if (!g->ready || !g->ksm_on) {
        res->ctx_st = AGX_EPOLICY;
        return AGX_EPOLICY;
    }
    if (slot != rc->slot || ctx != rc->ctx) {
        agx_log(g->dev.os, "agx: render slot %u is parked with context %u: it is reused by the same slot and context only (its channels carry the context id), not slot %u context %u\n", rc->slot, rc->ctx, slot, ctx);
        res->ctx_st = AGX_EINVAL;
        return AGX_EINVAL;
    }
    cfg = (struct agx_rnd_cfg){0};
    rctx_knobs(&cfg, slot, ctx, inherit, pol);
    for (unsigned i = 0; i < AGX_RB_COUNT; i++)
        if (agx_rnd_buf_bytes(&cfg, i) != rc->rnd.b[i].bytes) {
            agx_log(g->dev.os, "agx: render slot %u is parked with other buffer sizes than these knobs give (buffer %u: %u bytes parked, %u wanted): not reused\n", slot, i, (unsigned)rc->rnd.b[i].bytes,
                    (unsigned)agx_rnd_buf_bytes(&cfg, i));
            res->ctx_st = AGX_EINVAL;
            return AGX_EINVAL;
        }
    /* SECS0: the policy may have changed since the slot was parked (or the slot was adopted with the old masks and parked since): bring the tables in line while the record is out, the unpark invalidates again */
    if (agx_gpu_rctx_reconcile(g, rc, "reuse") < 0) {
        res->ctx_st = AGX_EIO;
        return AGX_EIO;
    }
    /* DWMCHAIN (ChainLate): an instance without chain slots (adopted at the attach, where the descriptor carries none, or made while ChainPasses was off) gets them now, while its context is parked: the
     * tables can change without the firmware reading them, the unpark below invalidates. The slot count follows ChainPasses; the RTM of an extra slot is capped (ChainRtmCap, else 512 KiB), so what a slot
     * takes from the OS layer (the Mm overflow once the pool is full) stays small. One try per instance; a refusal leaves it serial, as it was. The knobs of this hand-out are in force for the maps. */
    if (g->chain_late != 0 && g->chain_passes >= 2 && rc->rnd.chain.n < 2 && !rc->rnd.chain.late_tried) {
        const struct agx_rnd_cfg old = rc->rnd.cfg;
        agx_status lst;

        rc->rnd.cfg = cfg; /* the aliases and the slot 0 HW-buffer ID are taken from the knobs of this instance */
        lst = agx_rnd_chain_late(&g->dev, &g->mm, &g->ksm, &rc->rnd, slot, g->chain_passes, (uint64_t)(g->chain_rtm_cap_kib != 0 ? g->chain_rtm_cap_kib : AGX_RND_CHAIN_LATE_RTM_KIB) << 10);

        if (lst != AGX_OK) {
            g->chain_late_refused++; /* (a success leaves chain.unbound set: the bind below counts it) */
            agx_log(g->dev.os, "agx: chain: late slots of instance %u refused (status %d; allocated %d queues %d opb 0x%llx win6 0x%llx guat %d)\n", slot, (int)lst, (int)rc->rnd.allocated, (int)rc->rnd.queues,
                    (unsigned long long)rc->rnd.b[AGX_RB_OPB].gpu, (unsigned long long)rc->rnd.win6, rc->rnd.guat != NULL); /* DWMCHAIN-HW: DM3 refused 9 of 9 with no log line */
        }
        rc->rnd.cfg = old;
    }
    st = agx_gpu_ctx_unpark(g, ctx, rec);
    if (h != NULL && h->on_ctx != NULL)
        h->on_ctx(h->ctx, ctx, AGX_RCTX_CTX_REUSED, st, rec);
    res->ctx_st = st;
    if (st != AGX_OK)
        return st;
    if (h != NULL && h->on_ctx != NULL)
        h->on_ctx(h->ctx, ctx, AGX_RCTX_CTX_READY, AGX_OK, rec);
    rc->rnd.cfg = cfg;
    agx_rnd_rtm_dirty(&rc->rnd); /* RTMCAP: a context handed to another owner zeroes its RTMs once (RtmZeroPass 0) */
    /* DWMCHAIN: the slots made above are not known to the firmware yet. Record 0xf of each extra slot's HW-buffer ID is pushed now, with the context record in place and no job of this owner yet (what
     * agx_rnd_chan_setup does at create for slots made then; the recovery walk reads every bound ID). A failed bind drops the slots (chain.n 0: the instance runs serially, as before); their memory
     * stays mapped, the firmware may already know some of the IDs. */
    if (rc->rnd.chain.unbound) {
        uint32_t ev = 0, dr = 0, steps = 0;
        agx_status bs;

        agx_gpu_rctx_enter(g, rc);
        bs = agx_gpu_render_chain_bind(g, ms != 0 ? ms : 20, &ev, &dr, &steps);
        agx_gpu_rctx_leave(g, rc);
        if (bs == AGX_OK) {
            g->chain_late_ok++;
            agx_log(g->dev.os, "agx: chain: late slots of instance %u bound (%u wait steps)\n", slot, steps);
        } else {
            agx_log(g->dev.os, "agx: chain: late slots of instance %u could not be bound (status %d): the instance runs its passes one at a time\n", slot, (int)bs);
            rc->rnd.chain.n = rc->rnd.chain.cur = 0;
            rc->rnd.chain.busy = 0;
            rc->rnd.chain.unbound = 0;
            g->chain_late_refused++;
        }
    }
    rc->parked = 0;
    rc->ready = 1;
    rc->owners++;
    return AGX_OK;
}

agx_status agx_gpu_rctx_create_policy(struct agx_gpu *g, struct agx_gpu_rctx *rc, unsigned slot, unsigned ctx, const struct agx_rnd_cfg *inherit, uint32_t ms,
                                      const struct agx_gpu_rctx_hooks *h, struct agx_gpu_rctx_res *res, const struct agx_gpu_render_policy *pol)
{
    struct agx_gpu_rctx_res local;
    agx_status st;

    if (res == NULL)
        res = &local;
    *res = (struct agx_gpu_rctx_res){0};
    if (slot >= AGX_GPU_RCTX_MAX) {
        res->ctx_st = AGX_EINVAL;
        return AGX_EINVAL;
    }
    if (rc->parked)
        return rctx_reuse(g, rc, slot, ctx, inherit, ms, h, res, pol);
    if (rc->resume && (rc->slot != slot || rc->ctx != ctx))
        return AGX_EINVAL; /* a half-made instance belongs to its own slot and context */
    st = rctx_ctx(g, ctx, h);
    res->ctx_st = st;
    if (st != AGX_OK)
        return st;
    if (!rc->resume) {
        uint8_t *z = (uint8_t *)rc;

        for (size_t i = 0; i < sizeof *rc; i++)
            z[i] = 0;
        rc->slot = slot;
        rc->ctx = ctx;
        rc->owners = 1;
        rc->hwbuf = 1u + slot; /* HW-buffer ID of the heap (PM_PAGES): one per instance, 1 and 2 (the device's own instance keeps its default) */
    }
    rctx_knobs(&rc->rnd.cfg, slot, ctx, inherit, pol);
    if (h != NULL && h->on_knobs != NULL)
        h->on_knobs(h->ctx, &rc->rnd);
    rc->rnd.guat = &g->uctx[ctx - 1].uat;
    rc->rnd.user_off = g->render_user_off & AGX_RND_USER_OFF_VALID; /* SECS0: agx_rnd_alloc takes the masks from it */
    if (g->chain_passes >= 2) { /* CHAIN stage 1: the extra pass slots of this instance, allocated by agx_rnd_alloc below (a refusal there leaves the instance as it always was) */
        rc->rnd.chain.want = agx_rnd_chain_slots_for(slot, g->chain_passes);
        rc->rnd.chain.id_extra0 = agx_rnd_chain_id_extra0(slot);
        rc->rnd.chain.rtm_cap = (uint64_t)g->chain_rtm_cap_kib << 10; /* RTMCAP: 0 = the extra slots copy the instance's RTM size, as before */
    }
    rc->rnd.win6 = agx_rnd_s6_window(slot); /* range-6 window of this slot: the buffers the firmware's kick / render command engines read go to context 0 at these VAs (and the user context at the same VA) */
    /* the instance is g->rnd while its buffers are allocated and its channels registered (as the monitor ran it: every function below works on g->rnd, and a host that watches the
     * channel records, such as the scripted firmware of the host tests, finds them there). The hooks run swapped in. */
    agx_gpu_rctx_enter(g, rc);
    st = agx_rnd_alloc(&g->dev, &g->mm, &g->ksm, &g->rnd);
    res->alloc_st = st;
    res->alloc_done = 1;
    if (h != NULL && h->on_alloc != NULL)
        h->on_alloc(h->ctx, rc, st);
    if (st == AGX_OK) {
        uint32_t ev = 0;

        st = agx_gpu_render_queues(g, ms, &ev, &res->drained, &res->steps); /* chan_setup, the wait for the channel records, g->rnd.queues */
        res->chan_st = st;
        res->chan_done = 1;
    }
    agx_gpu_rctx_leave(g, rc);
    if (res->alloc_done && rc->rnd.allocated) /* SECS0: the masks and VAs of the new slot (nothing to reconcile: alloc used the policy) */
        agx_rnd_log_masks(&g->dev, &rc->rnd, slot, ctx, "create", rc->rnd.c0_only);
    rc->ready = st == AGX_OK && rc->rnd.queues;
    if (st == AGX_OK && !rc->ready)
        st = AGX_ETIMEDOUT;
    /* agx-p1: an allocation that failed leaves nothing the firmware knows of: the next create of this slot resumes it (its buffers and reservation are kept, never leaked) */
    rc->resume = st != AGX_OK && res->alloc_done && !res->chan_done;
    return st;
}

agx_status agx_gpu_rctx_create(struct agx_gpu *g, struct agx_gpu_rctx *rc, unsigned slot, unsigned ctx, const struct agx_rnd_cfg *inherit, uint32_t ms,
                               const struct agx_gpu_rctx_hooks *h, struct agx_gpu_rctx_res *res)
{
    return agx_gpu_rctx_create_policy(g, rc, slot, ctx, inherit, ms, h, res, NULL);
}

agx_status agx_gpu_rctx_destroy(struct agx_gpu *g, struct agx_gpu_rctx *rc)
{
    agx_status st;

    if (rc->parked || (!rc->ready && !rc->rnd.allocated))
        return AGX_EINVAL;
    if (rc->rnd.val_ta != 0 && !agx_rnd_done(&g->ksm, &rc->rnd, 2))
        return AGX_EAGAIN; /* its last job has not stamped: removing the record under it is the experiment of test d (outcome E2: a type-4 fault event), not a destroy */
    st = agx_gpu_ctx_park(g, rc->ctx); /* record removed + CPU TLBI by ASID, or AGX_EUNRESOLVED / nothing changed without the hook */
    if (st != AGX_OK)
        return st;
    st = agx_rnd_park(&g->dev, &g->mm, &rc->rnd); /* only after the TLBI: the user-half mappings go, the memory a later owner could read is zeroed */
    if (st == AGX_OK) { /* pool-001: the leaf tables of the last maintainer's own VAs go back to the pool (the record is removed: no walker uses these tables) */
        unsigned freed = 0;

        if (agx_uat_ctx_trim(&g->uctx[rc->ctx - 1].uat, &freed) == AGX_OK && freed != 0)
            agx_log_hot(g->dev.os, "agx: render slot %u (context %u) parked: %u table page(s) of the last owner given back to the pool\n", rc->slot, rc->ctx, freed);
    }
    rc->ready = 0;
    rc->parked = 1; /* parked even when the scrub reported a status: the record is gone, the slot is not usable until it is created again (which does not scrub twice) */
    return st;
}

void agx_gpu_rctx_pool_init(struct agx_gpu_rctx_pool *p)
{
    uint8_t *z = (uint8_t *)p;

    for (size_t i = 0; i < sizeof *p; i++)
        z[i] = 0;
    p->limit = AGX_GPU_UCTX_N < AGX_GPU_RCTX_PROVEN ? AGX_GPU_UCTX_N : AGX_GPU_RCTX_PROVEN;
}

unsigned agx_gpu_rctx_pool_set_limit(struct agx_gpu_rctx_pool *p, unsigned n)
{
    p->limit = n < 1 ? 1 : n > AGX_GPU_RCTX_SLOTS ? AGX_GPU_RCTX_SLOTS : n;
    return p->limit;
}

unsigned agx_gpu_rctx_pool_live(const struct agx_gpu_rctx_pool *p)
{
    unsigned n = 0;

    for (unsigned k = 0; k < AGX_GPU_RCTX_SLOTS; k++)
        n += p->state[k] == AGX_RSLOT_LIVE;
    return n;
}

struct agx_gpu_render_policy agx_gpu_rctx_slot_policy(const struct agx_gpu_render_policy *base, unsigned slot)
{
    struct agx_gpu_render_policy p = *base;

    if (slot >= AGX_GPU_RCTX_FULL_SLOTS && base->heap_blocks > AGX_GPU_POLICY_LIGHT_HEAP_BLOCKS) {
        p.heap_blocks = AGX_GPU_POLICY_LIGHT_HEAP_BLOCKS;
        p.listed_blocks = AGX_GPU_POLICY_LIGHT_LISTED_BLOCKS;
    }
    return p;
}

/* the slot the next acquire would use: the lowest PARKED one below the limit, else the lowest FREE one; AGX_GPU_RCTX_SLOTS = none */
static unsigned rctx_pick(const struct agx_gpu_rctx_pool *p, _Bool *reuse)
{
    unsigned k;

    *reuse = 0;
    for (k = 0; k < p->limit && k < AGX_GPU_RCTX_SLOTS; k++)
        if (p->state[k] == AGX_RSLOT_PARKED) {
            *reuse = 1;
            return k;
        }
    for (k = 0; k < p->limit && k < AGX_GPU_RCTX_SLOTS; k++) /* agx-p1: a half-made slot before a new one: it already holds memory and VA */
        if (p->state[k] == AGX_RSLOT_RETRY)
            return k;
    for (k = 0; k < p->limit && k < AGX_GPU_RCTX_SLOTS; k++)
        if (p->state[k] == AGX_RSLOT_FREE)
            return k;
    return AGX_GPU_RCTX_SLOTS;
}

uint64_t agx_gpu_rctx_pool_next_heap_bytes(const struct agx_gpu_rctx_pool *p, const struct agx_gpu_render_policy *base)
{
    _Bool reuse;
    const unsigned k = rctx_pick(p, &reuse);
    struct agx_gpu_render_policy sp;

    if (k >= AGX_GPU_RCTX_SLOTS)
        return UINT64_MAX;
    if (reuse || (p->state[k] == AGX_RSLOT_RETRY && p->rc[k].rnd.b[AGX_RB_PMB].va != NULL))
        return 0;
    sp = agx_gpu_rctx_slot_policy(base, k);
    return agx_gpu_render_policy_heap_bytes(&sp);
}

static uint64_t rnd_buf_bytes_held(const struct agx_rnd *r)
{
    uint64_t n = 0;

    for (unsigned i = 0; i < AGX_RB_COUNT; i++)
        if (r->b[i].va != NULL)
            n += r->b[i].bytes;
    return n;
}

void agx_gpu_rctx_pool_use(const struct agx_gpu *g, const struct agx_gpu_rctx_pool *p, struct agx_gpu_pool_use *u)
{
    *u = (struct agx_gpu_pool_use){0};
    u->dev_bytes = rnd_buf_bytes_held(&g->rnd);
    if (g->rnd.rpl.arena_va != NULL)
        u->replay_arena += AGX_RPL_ARENA_BYTES;
    if (g->rnd.rpl.own.have)
        u->replay_own += g->rnd.rpl.own.bytes;
    for (unsigned k = 0; k < AGX_GPU_RCTX_SLOTS; k++) {
        const struct agx_rnd *r = &p->rc[k].rnd;
        const uint64_t b = rnd_buf_bytes_held(r);

        if (p->state[k] == AGX_RSLOT_LIVE)
            u->live++;
        else if (p->state[k] == AGX_RSLOT_PARKED)
            u->parked++;
        else if (b != 0)
            u->other++;
        u->slot_bytes += b;
        if (r->rpl.arena_va != NULL)
            u->replay_arena += AGX_RPL_ARENA_BYTES;
        if (r->rpl.own.have)
            u->replay_own += r->rpl.own.bytes;
    }
}

unsigned agx_gpu_rctx_pool_dying(const struct agx_gpu_rctx_pool *p)
{
    unsigned n = 0;

    for (unsigned k = 0; k < AGX_GPU_RCTX_SLOTS; k++)
        n += p->state[k] == AGX_RSLOT_DYING;
    return n;
}

unsigned agx_gpu_rctx_pool_reap(struct agx_gpu *g, struct agx_gpu_rctx_pool *p)
{
    unsigned left = 0;

    for (unsigned k = 0; k < AGX_GPU_RCTX_SLOTS; k++) {
        agx_status st;

        if (p->state[k] != AGX_RSLOT_DYING)
            continue;
        st = agx_gpu_rctx_destroy(g, &p->rc[k]);
        if (st == AGX_EAGAIN) {
            left++;
            continue;
        }
        p->state[k] = st == AGX_OK ? AGX_RSLOT_PARKED : AGX_RSLOT_ORPHAN;
        if (st != AGX_OK)
            agx_log(g->dev.os, "agx: render contexts: slot %u (context %u) could not be released on retry (status %d): it is not handed out again in this boot\n", k, k + 1, (int)st);
    }
    return left;
}

unsigned agx_gpu_rctx_pool_park_all(struct agx_gpu *g, struct agx_gpu_rctx_pool *p)
{
    unsigned bad = 0, waited = 0;
    agx_status last[AGX_GPU_RCTX_SLOTS] = {0};

    p->stop_live = 0;
    for (unsigned k = 0; k < AGX_GPU_RCTX_SLOTS; k++) {
        if (p->state[k] != AGX_RSLOT_LIVE && p->state[k] != AGX_RSLOT_DYING)
            continue;
        p->stop_live |= 1u << k;
        last[k] = agx_gpu_rctx_destroy(g, &p->rc[k]);
        p->state[k] = last[k] == AGX_OK ? AGX_RSLOT_PARKED : last[k] == AGX_EAGAIN ? AGX_RSLOT_DYING : AGX_RSLOT_ORPHAN;
    }
    /* SLOTPARK: a slot whose last job has not stamped yet is not carried over (its registration stays, every later instance of the boot quarantines it): nothing submits any more, so
     * give the jobs in flight a bounded time to stamp and park them then. A job that never stamps (a hang) keeps its slot DYING: not carried, quarantined, as before. */
    while (agx_gpu_rctx_pool_dying(p) != 0 && waited < AGX_GPU_RCTX_STOP_WAIT_US) {
        agx_udelay(g->dev.os, AGX_GPU_RCTX_STOP_STEP_US);
        waited += AGX_GPU_RCTX_STOP_STEP_US;
        for (unsigned k = 0; k < AGX_GPU_RCTX_SLOTS; k++) {
            if (p->state[k] != AGX_RSLOT_DYING)
                continue;
            last[k] = agx_gpu_rctx_destroy(g, &p->rc[k]);
            if (last[k] != AGX_EAGAIN)
                p->state[k] = last[k] == AGX_OK ? AGX_RSLOT_PARKED : AGX_RSLOT_ORPHAN;
        }
    }
    for (unsigned k = 0; k < AGX_GPU_RCTX_SLOTS; k++) {
        if (last[k] == AGX_OK || (p->state[k] != AGX_RSLOT_DYING && p->state[k] != AGX_RSLOT_ORPHAN))
            continue;
        bad++;
        agx_log(g->dev.os, "agx: render contexts: slot %u (context %u) could not be parked at the stop (status %d%s)\n", k, k + 1, (int)last[k],
                last[k] == AGX_EAGAIN ? ": its last job did not stamp in the stop's wait" : "");
    }
    if (waited != 0)
        agx_log(g->dev.os, "agx: render contexts: the stop waited %u us for unstamped jobs, %u slot(s) still not parked\n", waited, bad);
    return bad;
}

/* SLOTPARK: the stale-slot test of the acquire, for one slot */
static _Bool rctx_stale(struct agx_gpu *g, const struct agx_gpu_rctx_pool *p, unsigned k)
{
    return p->state[k] == AGX_RSLOT_FREE && g->mm.uat != NULL && agx_uat_any_mapped(g->mm.uat, agx_rnd_s6_window(k), agx_rnd_s6_window_bytes(agx_rnd_s6_window(k)));
}

unsigned agx_gpu_rctx_pool_quarantine_stale(struct agx_gpu *g, struct agx_gpu_rctx_pool *p)
{
    unsigned n = 0;

    for (unsigned k = 0; k < AGX_GPU_RCTX_SLOTS; k++)
        if (rctx_stale(g, p, k)) {
            p->state[k] = AGX_RSLOT_BROKEN;
            n++;
        }
    return n;
}

agx_status agx_gpu_rctx_pool_acquire(struct agx_gpu *g, struct agx_gpu_rctx_pool *p, const struct agx_rnd_cfg *inherit, uint32_t ms, const struct agx_gpu_render_policy *pol,
                                     struct agx_gpu_rctx **out, struct agx_gpu_rctx_res *res)
{
    unsigned k;
    _Bool reuse = 0;
    agx_status st;
    struct agx_gpu_render_policy sp = {0};
    struct agx_gpu_rctx_res local;

    if (res == NULL)
        res = &local;
    *res = (struct agx_gpu_rctx_res){0};   /* the refusal returns below leave the steps unset: the caller logs them */
    *out = NULL;
    if (agx_gpu_rctx_pool_dying(p) != 0)
        (void)agx_gpu_rctx_pool_reap(g, p);
    k = rctx_pick(p, &reuse);
    /* SWAPFIX: a never-made slot whose window already has leaves in context 0 was made by an earlier driver instance of this firmware boot and not carried over (the stop carries
     * only parked slots). Its queue pair is still registered with the firmware: a second registration crashed it (G-SWAP 162, hazard 29). Such a slot is never handed out. */
    while (k < p->limit && k < AGX_GPU_RCTX_SLOTS && rctx_stale(g, p, k)) {
        p->state[k] = AGX_RSLOT_BROKEN;
        agx_log(g->dev.os, "agx: render contexts: slot %u (context %u) was made by an earlier driver instance and not carried over (its window is mapped): quarantined for this boot\n", k, k + 1);
        k = rctx_pick(p, &reuse);
    }
    if (k >= p->limit || k >= AGX_GPU_RCTX_SLOTS) {
        agx_log(g->dev.os, "agx: render contexts: the limit of %u simultaneous contexts is reached (live %u; dying %u; a slot whose context could not be released is lost for this boot): creation refused\n",
                p->limit, agx_gpu_rctx_pool_live(p), agx_gpu_rctx_pool_dying(p));
        return AGX_EPOLICY;
    }
    if (pol != NULL)
        sp = agx_gpu_rctx_slot_policy(pol, k);
    st = agx_gpu_rctx_create_policy(g, &p->rc[k], k, k + 1, inherit, ms, NULL, res, pol != NULL ? &sp : NULL);
    if (st != AGX_OK) {
        const _Bool was_retry = p->state[k] == AGX_RSLOT_RETRY;

        if (!reuse) {
            if (p->rc[k].resume && (!was_retry || ++p->rc[k].retries < AGX_GPU_RCTX_RETRIES))
                p->state[k] = AGX_RSLOT_RETRY;  /* agx-p1: the allocation failed, nothing was registered: resumed by a later acquire (M2-PREP 61: these slots were lost) */
            else if (!res->alloc_done && !was_retry)
                p->state[k] = AGX_RSLOT_FREE;   /* refused before anything was allocated */
            else
                p->state[k] = AGX_RSLOT_BROKEN; /* the channels were set up part way (or resumes kept failing): never released while the firmware is live */
        }
        agx_log(g->dev.os, "agx: render contexts: slot %u (context %u) %s failed: status %d (alloc %d, channels %s): slot %s\n", k, k + 1, reuse ? "reuse" : was_retry ? "resume" : "create", (int)st,
                (int)res->alloc_st, res->chan_done ? "set up" : "not set up",
                p->state[k] == AGX_RSLOT_RETRY ? "kept for a resume" : p->state[k] == AGX_RSLOT_FREE ? "free again" : p->state[k] == AGX_RSLOT_PARKED ? "still parked" : "lost for this boot");
        return st;
    }
    p->rc[k].resume = 0;
    p->rc[k].retries = 0;
    p->state[k] = AGX_RSLOT_LIVE;
    *out = &p->rc[k];
    return AGX_OK;
}

agx_status agx_gpu_rctx_pool_release(struct agx_gpu *g, struct agx_gpu_rctx_pool *p, struct agx_gpu_rctx *rc)
{
    unsigned k;
    agx_status st;

    for (k = 0; k < AGX_GPU_RCTX_SLOTS; k++)
        if (&p->rc[k] == rc)
            break;
    if (k == AGX_GPU_RCTX_SLOTS || p->state[k] != AGX_RSLOT_LIVE)
        return AGX_EINVAL;
    st = agx_gpu_rctx_destroy(g, rc);
    if (st == AGX_EAGAIN) { /* the last job has not stamped: the owner is gone, the slot stays counted and is parked by a later reap (acquire / stop) */
        p->state[k] = AGX_RSLOT_DYING;
        agx_log(g->dev.os, "agx: render contexts: slot %u (context %u): the last job has not stamped, the park is retried later\n", k, k + 1);
        return st;
    }
    p->state[k] = st == AGX_OK ? AGX_RSLOT_PARKED : AGX_RSLOT_ORPHAN;
    if (st != AGX_OK)
        agx_log(g->dev.os, "agx: render contexts: slot %u (context %u) could not be released (status %d): it is not handed out again in this boot\n", k, k + 1, (int)st);
    return st;
}

int agx_gpu_rctx_pick_owner_slot(uint32_t hwbuf_id, struct agx_gpu_rctx *const *rc, unsigned n, unsigned *slot)
{
    int hit = -1;
    unsigned hs = 0;

    for (unsigned i = 0; i < n; i++) {
        int s = rc[i]->hwbuf == hwbuf_id ? 0 : agx_rnd_chain_slot_of(&rc[i]->rnd, hwbuf_id); /* CHAIN stage 1: the IDs of an instance's extra slots */

        if (s >= 0) {
            if (hit >= 0)
                return -1;
            hit = (int)i;
            hs = (unsigned)s;
        }
    }
    if (slot != NULL)
        *slot = hit >= 0 ? hs : 0;
    return hit;
}

int agx_gpu_rctx_pick_owner(uint32_t hwbuf_id, struct agx_gpu_rctx *const *rc, unsigned n)
{
    return agx_gpu_rctx_pick_owner_slot(hwbuf_id, rc, n, NULL);
}

unsigned agx_gpu_rctx_events(struct agx_gpu *g, struct agx_gpu_rctx *const *rc, unsigned n, uint32_t *seen, const struct agx_gpu_rctx_ev6_hooks *h)
{
    unsigned unowned = 0;

    while (*seen < g->fwr.memreqs) {
        struct agx_rnd_grow d;
        struct agx_gpu_event6 r;
        struct agx_gpu_render_params p;
        unsigned osl = 0;
        int o;

        (*seen)++;
        agx_gpu_render_event6_decode(g, *seen, &d);
        o = agx_gpu_rctx_pick_owner_slot(d.slot, rc, n, &osl);
        if (o < 0) {
            unowned++;
            if (h != NULL && h->on_unowned != NULL)
                h->on_unowned(h->ctx, *seen, d.slot); /* merge of 2ad55dba: the request's own number, not the newest */
            continue;
        }
        agx_gpu_rctx_enter(g, rc[o]);
        agx_gpu_render_params_default(g, 0, &p); /* the maintainer's knobs (GROW, PM_EXPOSE, ...) */
        agx_rnd_slot_select(&g->rnd, osl);
        agx_gpu_render_event6_reply(g, &p, &d, &r);
        agx_rnd_slot_select(&g->rnd, 0);
        agx_gpu_rctx_leave(g, rc[o]);
        if (h != NULL && h->on_served != NULL) {
            uint32_t nr;
            const uint32_t *e = agx_gpu_render_event6_dwords(g, *seen, &nr);

            h->on_served(h->ctx, rc[o], e, nr, &d, &r);
        }
    }
    return unowned;
}
