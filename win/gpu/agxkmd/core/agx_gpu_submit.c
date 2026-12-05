/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* S4: agx_gpu_submit_render, see agx_gpu_submit.h. Needs the validator of the ABI, win/gpu/agxumd/agx_submit_abi.c, linked unchanged: the kernel driver gets it through
 * core/agx_submit_abi_unit.c, the monitor through openboot/src/agxcore/agx_submit_abi.c, the host tests list it. */
#include "agx_gpu_submit.h"
#include "agx_render_replay.h"

static uint64_t kv(const struct agx_rnd_cfg *c, unsigned id)
{
    return c->set[id] ? c->v[id] : agx_rnd_knob_default(id);
}

/* [va, va + size) lies in the staged segments of the context (their union: a range may cross from one segment into the next); for a process submission (rpl.pvm set): in the memory the
 * process has mapped in its own GPU tables (DWMSEG.md: no fixed segment list, any VA VidMm chose) */
static _Bool staged_range(const struct agx_rnd *r, uint64_t va, uint64_t size)
{
    uint64_t cur = va, end;

    if (r->rpl.pvm != NULL)
        return agx_vmap_covers_gpu(r->rpl.pvm, va, size);
    if (size == 0)
        return 1;
    if (size > UINT64_MAX - va)
        return 0;
    end = va + size;
    while (cur < end) {
        _Bool hit = 0;

        for (unsigned i = 0; i < r->rpl.nseg && !hit; i++)
            if (cur >= r->rpl.dst[i] && cur - r->rpl.dst[i] < r->rpl.size[i]) {
                cur = r->rpl.dst[i] + r->rpl.size[i];
                hit = 1;
            }
        if (!hit)
            return 0;
    }
    return 1;
}

/* the tag plane of a compressed w x h target, as core/agx_fbc.c agx_fbc_layout sizes it (16 B/px metadata tiles of 16 x 8: npot(max(w, 16)) / 16 * npot(max(h, 16)) / 16 * 8, twice at 16 B/px,
 * rounded to 128; 640 x 480 RGBA8: 0x4000, the plane behind the 4x data of PMSR3). Copied, not linked, so this file keeps no dependency on agx_fbc.c. w, h <= 2^14: < 2^26 */
static uint64_t msaa_tag_bytes(uint32_t w, uint32_t h, uint32_t bpp)
{
    uint64_t mw = 1, mh = 1, t;

    while (mw < (w > 16 ? w : 16))
        mw <<= 1;
    while (mh < (h > 16 ? h : 16))
        mh <<= 1;
    t = (mw / 16) * (mh / 16) * (bpp == 16 ? 2u : 1u) * 8u;
    return (t + 127u) & ~(uint64_t)127u;
}

static const uint16_t user_addr_off[AGX_USER_ADDR_WORD_COUNT] = { AGX_USER_ADDR_WORD_TABLE };

/* F1 of review 2: every non-zero address word of the user block (the generated table of agx_user_block.h) names memory that is staged for the context. The validator only bounds them
 * to the user half [user_va_min, user_va_max), and the buffers the core owns for the firmware (TA / 3D records, PM state, RTM, ...) lie inside that window, in the submitter's user
 * context as well (U2: only the kick queues are out of its reach, see agx_gpu_submit.h "F1 after U2"): a word that pointed at one of them would make the GPU write into kernel / firmware
 * state. The staged segments of the instance do not include them, so an address word cannot name one; what is not covered is every address the job forms by itself
 * (AGX UNRESOLVED(job-extent), AGX UNRESOLVED(user-writable-kernel-pages)). user: the AGX_USER_BLOCK_BYTES of the validated copy. The words that the core mirrors into the 3D
 * record (agx_rpl_mirror) are either address words (this check) or covered by the value list of agx_user_seen.h (agx_submit_abi.c); test_light proves the partition.
 * AGX UNRESOLVED(address-word-extent): the object an address word points at has no size in the block, so one byte at the address must be staged, not the whole object. Returns the
 * offset of the first bad word + 1, 0 when every word is fine. */
static unsigned user_addrs_staged(const struct agx_rnd *r, const uint8_t *user)
{
    for (unsigned i = 0; i < AGX_USER_ADDR_WORD_COUNT; i++) {
        uint64_t w;

        agx_abi_copy(&w, user + user_addr_off[i], sizeof w);
        if (w != 0 && !staged_range(r, w, 1))
            return (unsigned)user_addr_off[i] + 1;
    }
    return 0;
}

AGX_STATIC_ASSERT(sizeof(agx_cmd_render) == AGX_JOBSNAP_HEAD_BYTES, jobsnap_head_bytes);
AGX_STATIC_ASSERT(AGX_USER_ADDR_WORD_COUNT == AGX_JOBSNAP_ADDR_WORDS, jobsnap_addr_words);

/* DWMHANG.md Q4: what the hang report needs of the pass about to be kicked (core/agx_jobsnap.h): the head, the user-block address words and the extents the process has mapped (or the
 * staged segments of a replay). Only copies; overwritten at every kick. */
static void agx_jobsnap_take(struct agx_gpu *g, const agx_cmd_render *head, const uint8_t *user, unsigned pass, unsigned pass_count)
{
    struct agx_jobsnap *j = &g->jsnap;
    const struct agx_rnd *r = &g->rnd;

    j->valid = 1;
    j->job_n = r->job_n + 1;
    j->pass = pass;
    j->pass_count = pass_count;
    j->ctx = 0;
    agx_abi_copy(j->head, head, sizeof j->head);
    for (unsigned i = 0; i < AGX_USER_ADDR_WORD_COUNT; i++) {
        j->addr_off[i] = user_addr_off[i];
        agx_abi_copy(&j->addr[i], user + user_addr_off[i], sizeof j->addr[i]);
    }
    j->next = 0;
    j->nseg = 0;
    if (r->rpl.pvm != NULL) {
        j->next = r->rpl.pvm->n;
        for (unsigned k = 0; k < r->rpl.pvm->n && k < AGX_JOBSNAP_EXT; k++) {
            j->ext_va[k] = r->rpl.pvm->e[k].va;
            j->ext_bytes[k] = r->rpl.pvm->e[k].bytes;
        }
    } else {
        j->nseg = r->rpl.nseg;
        for (unsigned k = 0; k < r->rpl.nseg && k < AGX_JOBSNAP_EXT; k++) {
            j->ext_va[k] = r->rpl.dst[k];
            j->ext_bytes[k] = r->rpl.size[k];
        }
    }
}

/* the knobs of one record: back to what they were before the context was staged, then what agx_rnd_replay does after staging (the knobs of the user block, REPLAY, the render target) */
static void derive_knobs(struct agx_rnd *r, const agx_cmd_render *head, uint32_t uma_fixed, uint32_t chain_dep_ta)
{
    const uint64_t replay = r->rpl.cfg_post.set[AGX_RK_REPLAY] ? r->rpl.cfg_post.v[AGX_RK_REPLAY] : 1;

    r->cfg = r->rpl.cfg_pre;
    if (uma_fixed)
        (void)agx_rnd_cfg_set(&r->cfg, AGX_RK_UMA_FIXED, uma_fixed);
    (void)agx_rpl_knobs_keep(r->rpl.rec, sizeof r->rpl.rec, &r->cfg, (unsigned)kv(&r->cfg, AGX_RK_RPL_KEEP)); /* RPL_KEEP: a hand-set knob of cfg_pre wins, as in the replay path */
    if (chain_dep_ta) { /* CHAIN stage 0a: the TA kick waits for the previous 3D (always complete in this serial flow); type 1 is the only value proven on the M5 (3D <- TA), 2 = the kext's */
        (void)agx_rnd_cfg_set(&r->cfg, AGX_RK_DEP_TA, 1);
        (void)agx_rnd_cfg_set(&r->cfg, AGX_RK_DEPT_TA, chain_dep_ta == 2 ? 2 : 1);
    }
    (void)agx_rnd_cfg_set(&r->cfg, AGX_RK_RT_VA, head->color.va);
    (void)agx_rnd_cfg_set(&r->cfg, AGX_RK_REPLAY, replay);
    { /* the driver's heap policy for an instance whose heap was allocated before the submission was known (the device's own, `render 20 0`): growth service on when the heap has a pool; an
       * instance of agx_gpu_rctx_create got every policy knob at creation (set in cfg_pre already, nothing to do) */
        const struct agx_gpu_render_policy pol = agx_gpu_render_policy_driver();

        (void)agx_gpu_render_policy_apply_run(&r->cfg, &pol);
    }
    if (r->grow_fallback) { /* a job of this instance had a growth request refused: no growth for its re-run and the following jobs (partial renders + level-1 recovery: dn-16a / dn-16d, dn-17r,
                             * the task notes Part A "fallback re-run"). The defined behaviour for a scene beyond the heap; the policy's heap covers the measured scenes (agx_gpu.h) */
        (void)agx_rnd_cfg_set(&r->cfg, AGX_RK_GROW, 0);
        (void)agx_rnd_cfg_set(&r->cfg, AGX_RK_TA_PMFLAG, 0);
    }
}

struct submit_ev6 {
    _Bool no_block;
};

static void submit_event6_done(void *ctx, const struct agx_gpu_event6 *r)
{
    if (r->no_block)
        ((struct submit_ev6 *)ctx)->no_block = 1;
}

static void latch(struct agx_gpu *g, struct agx_gpu_submit_res *res, unsigned pass, const char *what)
{
    g->partial_latched = 1;
    g->latch_hung = 0; /* set again by the hang branch alone */
    g->latch_fault = 0; /* set again by the fault branch alone */
    g->latch_pm = 1;    /* SECS2: any other kind; the hang / fault branches below drop it again */
    res->latched_now = 1;
    agx_log(g->dev.os, "agx: submit: pass %u: %s (PM S2+0x54 = 0x%x, S1+0x70 = 0x%x): AGX UNRESOLVED(partial-state): partial renders are avoided first (growth service on, a heap with headroom: "
                       "agx_gpu_render_policy_driver, the task notes pc-E3 / pc-E4) and, when one happened anyway (S1+0x70 non-zero), followed by the level-1 recovery (without it the first TA job after it "
                       "hangs, in any context and queue: the task notes, the task notes); the cases the results do not cover (S2+0x54 non-zero with S1+0x70 zero, a hang, a type-4 event, "
                       "an event 6 without a block, i.e. the growth pool is used up, a recovery that did not complete) are not understood, every later submission is refused until the next boot\n",
            pass, what, (unsigned)res->s2_54, (unsigned)res->s1_70);
}

_Bool agx_latch_proc_refused(unsigned n)
{
    return n >= AGX_LATCH_PROC_CAP;
}

void agx_latch_proc_note(unsigned *n, _Bool latched_now)
{
    if (latched_now && *n < 0xffffffffu)
        (*n)++;
}

_Bool agx_gpu_latch_worker_owned(const struct agx_gpu *g)
{
    return g->partial_latched && (g->latch_fault || g->latch_pm);
}

static agx_status refuse(struct agx_gpu *g, struct agx_gpu_submit_res *res, enum agx_submit_why why, unsigned pass, agx_status st, const char *msg)
{
    res->why = why;
    res->failed_pass = pass;
    agx_log(g->dev.os, "agx: submit: pass %u refused: %s\n", pass, msg);
    return st;
}

/* Every check of pass i of a blob that must hold before any of its words is used (moved out of submit_passes unchanged; CHAIN stage 1 runs it for every pass of a chained blob before the first kick): the record's
 * ranges, the user block's address words, the target size / layers / samples, GROW < 2. On AGX_OK r->rpl.rec is the validated user block of the pass and r->cfg its knobs (derive_knobs, with the TA kick's
 * previous-3D parent forced on when `chain_dep_ta` says so); head = the record's head. Otherwise res->why / failed_pass are set and the status is the refusal's. Nothing is sent. */
static agx_status pass_check(struct agx_gpu *g, unsigned i, const uint8_t *rec, agx_cmd_render *head, uint32_t chain_dep_ta, struct agx_gpu_submit_res *res)
{
    struct agx_rnd *r = &g->rnd;
    uint64_t need, smp;
    unsigned bad;

    agx_abi_copy(head, rec, sizeof *head);
    if (!staged_range(r, head->vdm_stream.va, head->vdm_stream.size) || !staged_range(r, head->state.va, head->state.size) || !staged_range(r, head->shaders.va, head->shaders.size) ||
        !staged_range(r, head->color.va, head->color.size_bytes)) {
        agx_log(g->dev.os, "agx: submit: pass %u ranges: stream %llx+%llx %s, state %llx+%llx %s, shaders %llx+%llx %s, target %llx+%llx %s; %u staged segment(s) / process extent(s)\n", i,
                (unsigned long long)head->vdm_stream.va, (unsigned long long)head->vdm_stream.size, staged_range(r, head->vdm_stream.va, head->vdm_stream.size) ? "ok" : "MISSING",
                (unsigned long long)head->state.va, (unsigned long long)head->state.size, staged_range(r, head->state.va, head->state.size) ? "ok" : "MISSING",
                (unsigned long long)head->shaders.va, (unsigned long long)head->shaders.size, staged_range(r, head->shaders.va, head->shaders.size) ? "ok" : "MISSING",
                (unsigned long long)head->color.va, (unsigned long long)head->color.size_bytes, staged_range(r, head->color.va, head->color.size_bytes) ? "ok" : "MISSING",
                r->rpl.pvm != NULL ? r->rpl.pvm->n : r->rpl.nseg);
        for (unsigned k = 0; r->rpl.pvm != NULL && k < r->rpl.pvm->n && k < 64; k++)
            agx_log(g->dev.os, "agx: submit:   extent %u: %llx+%llx\n", k, (unsigned long long)r->rpl.pvm->e[k].va, (unsigned long long)r->rpl.pvm->e[k].bytes);
        for (unsigned k = 0; k < r->rpl.nseg; k++)
            agx_log(g->dev.os, "agx: submit:   seg %u: %llx+%x\n", k, (unsigned long long)r->rpl.dst[k], (unsigned)r->rpl.size[k]);
    }
    if (!staged_range(r, head->vdm_stream.va, head->vdm_stream.size) || !staged_range(r, head->state.va, head->state.size) || !staged_range(r, head->shaders.va, head->shaders.size) ||
        !staged_range(r, head->color.va, head->color.size_bytes))
        return refuse(g, res, AGX_SUBMIT_WHY_RANGE, i, AGX_EINVAL, "a range of the record is not in the staged memory of the context (stream, state, shaders or target)");
    if (r->rpl.rt_bytes != 0 && head->color.va != r->rpl.rt_gpu)
        return refuse(g, res, AGX_SUBMIT_WHY_RANGE, i, AGX_EINVAL, "the target is not the render target of the staged context");
    bad = user_addrs_staged(r, rec + sizeof *head);
    if (bad != 0) {
        agx_log(g->dev.os, "agx: submit: pass %u: user block word +0x%x names memory that is not staged for the context (nothing was changed or sent)\n", i, bad - 1);
        return refuse(g, res, AGX_SUBMIT_WHY_RANGE, i, AGX_EINVAL, "an address word of the user block is not in the staged memory of the context");
    }
    agx_abi_copy(r->rpl.rec, rec + sizeof *head, sizeof r->rpl.rec); /* the validated copy of the user block: the mirror words of the 3D record are read from it */
    derive_knobs(r, head, g->uma_reserve_fixed, chain_dep_ta);
    if (g->uma_log_n < 32 || (g->uma_log_n & 63) == 0) /* UMA: the page-reserve registers of this job (rate limited: the first 32, then every 64th) */
        agx_log(g->dev.os, "agx: submit: pass %u: UMA page reserve (UmaReserveFixed %u): 3D reg 0xa5a8 = 0x%016llx (user word2 0x%x), TA reg 0xa5a0 = 0x%016llx (user word2 0x%x)\n", i, (unsigned)g->uma_reserve_fixed,
                (unsigned long long)agx_rnd_ptc_reg(kv(&r->cfg, AGX_RK_K3_828)), (unsigned)(r->rpl.rec[0x560] | r->rpl.rec[0x561] << 8 | r->rpl.rec[0x562] << 16 | (uint32_t)r->rpl.rec[0x563] << 24), (unsigned long long)agx_rnd_ptc_reg(kv(&r->cfg, AGX_RK_TA_PTC)),
                (unsigned)(r->rpl.rec[0x150] | r->rpl.rec[0x151] << 8 | r->rpl.rec[0x152] << 16 | (uint32_t)r->rpl.rec[0x153] << 24));
    g->uma_log_n++;
    /* F3 of review 2: the size the knobs say (from the user block, 64-bit) is the size the record's descriptor says, one layer. The validator bounds the descriptor
     * (width, height <= AGX_SUBMIT_MAX_DIM), so equality bounds the knobs, and the product below cannot wrap: W = H = 0x80000000 made W * H * 4 wrap to 0 in 64 bits */
    /* LAYERED4 (R10): a layered pass (g8_layer_vs_rgba32f / g9_layer_vs_level1: 8 slices, g8_layer_vs_rgba8 / r2_f_layered: 4) has the layer knob equal to the user block word +0x898, which derive_knobs took
     * from it (1 < ly <= 2048): only 4 and 8 pass, 1 is the single layer; the descriptor still says one layer (agx_submit_abi.c user_trip_layer_count) */
    {
        uint32_t ly = (uint32_t)kv(&r->cfg, AGX_RK_LAYERS), uly;

        agx_abi_copy(&uly, r->rpl.rec + 0x898, sizeof uly);
        if (uly > 1)
            agx_log(g->dev.os, "agx: submit: pass %u: layered pass: layers knob %u, user word +0x898 %u (LAYERED4)\n", i, (unsigned)ly, (unsigned)uly);
        if (kv(&r->cfg, AGX_RK_RT_W) != head->color.width || kv(&r->cfg, AGX_RK_RT_H) != head->color.height || !agx_submit_layers_ok(ly, uly))
            return refuse(g, res, AGX_SUBMIT_WHY_TARGET, i, AGX_EINVAL, "the target size or layers the user block asks for differ from the target descriptor of the record (one layer, or 4 / 8 as the user block's layer word)");
    }
    /* MSKMD: the sample count. The descriptor says one sample (the validator keeps that); the user block word rec+0x848 (RTM+0x48) may say 2, 4 or 8, the counts a capture proves (r_ms2 / r_ms4 /
     * r_ms8, macOS 27.3, hardware replay PASS; g3_ms4_*, g6_ms4_*; PMSR3 dumped 16 live 4x passes). The knob must be the word: derive_knobs sets it from the word for 2 / 4 / 8 only, and a hand-set
     * knob (RPL_KEEP) could disagree with it either way */
    {
        uint32_t uw;

        agx_abi_copy(&uw, r->rpl.rec + 0x848, sizeof uw);
        smp = kv(&r->cfg, AGX_RK_SAMPLES);
        if ((smp != 1 && smp != 2 && smp != 4 && smp != 8) || ((uw == 2 || uw == 4 || uw == 8) ? smp != uw : smp != 1))
            return refuse(g, res, AGX_SUBMIT_WHY_TARGET, i, AGX_EINVAL, "the sample count of the target is not one of the captured counts (1, 2, 4, 8) or differs from the user block's sample word");
    }
    /* the extent a target of `smp` samples needs behind its descriptor: W * H * bpp * smp of sample data, plus (compressed, smp > 1) the tag plane. W, H <= AGX_SUBMIT_MAX_DIM (2^14, the validator),
     * bpp <= 16 (agx_fmt_bpp), smp <= 8: W * H * bpp * smp <= 2^14 * 2^14 * 2^4 * 2^3 = 2^35, the tag plane < 2^26: the sum cannot wrap in 64 bits. One sample keeps today's rule (W * H * bpp; the
     * tag plane of a single-sample target is not part of size_bytes' lower bound, agx_submit_abi.h AGX UNRESOLVED(compressed-extent)). PMSR3: 640 x 480 RGBA8 4x = 0x4b0000 + tag 0x4000 <= 0x4c0000 */
    need = (uint64_t)head->color.width * head->color.height * agx_fmt_bpp(head->color.format); /* the validator refused an id without a size */
    if (smp > 1) {
        need *= smp;
        if (head->color.layout == AGX_LAYOUT_COMPRESSED)
            need += msaa_tag_bytes(head->color.width, head->color.height, agx_fmt_bpp(head->color.format));
    }
    if (need > head->color.size_bytes)
        return refuse(g, res, AGX_SUBMIT_WHY_RANGE, i, AGX_EINVAL, "the target size (samples included) the user block asks for is larger than the target of the record");
    if (kv(&r->cfg, AGX_RK_GROW) >= 2)
        return refuse(g, res, AGX_SUBMIT_WHY_GROW, i, AGX_EPOLICY, "GROW mode 2 (answer \"not grown\") is never allowed on this path");
    return AGX_OK;
}

static agx_status submit_passes(struct agx_gpu *g, const uint8_t *blob, const agx_submit_hdr *hdr, uint32_t ms, struct agx_gpu_submit_res *res)
{
    struct submit_ev6 ev6 = {0};
    struct agx_gpu_render_hooks hk = {0};
    struct agx_rnd *r = &g->rnd;

    hk.on_event6_done = submit_event6_done;
    hk.ctx = &ev6;
    for (unsigned i = 0; i < hdr->pass_count; i++) {
        const uint8_t *rec = blob + sizeof *hdr + (size_t)i * AGX_RENDER_REC_BYTES;
        agx_cmd_render head;
        uint32_t s2, s1;
        _Bool refused, rerun;

        {
            const agx_status pst = pass_check(g, i, rec, &head, g->chain_dep_ta, res);

            if (pst != AGX_OK)
                return pst;
        }
        rerun = 0;
again:
        {
            struct agx_gpu_verdict first;
            unsigned gtries = 0;
            int gv = agx_gpu_dvfs_guard_retry(g, 0, &res->guard, &first, &gtries);

            if (gtries > 1) { /* the first judgement refused: log what it saw, and whether a later one passed (INTEGRATION.md 152) */
                agx_gpu_guard_log(g, "submit (first judgement)", &first);
                agx_log(g->dev.os, "agx: submit: pass %u: the DVFS guard %s after %u judgement(s)\n", i, gv == AGX_DVFS_OK ? "PASSED" : "kept refusing", gtries);
            }
            if (gv != AGX_DVFS_OK)
                agx_gpu_guard_log(g, "submit (last judgement)", &res->guard);
        }
        if (res->guard.v != AGX_DVFS_OK) {
            agx_log(g->dev.os, "agx: submit: pass %u: kick refused by the DVFS guard: %s (class %d), nothing was sent\n", i, res->guard.reason, res->guard.v);
            res->why = AGX_SUBMIT_WHY_GUARD;
            res->failed_pass = i;
            return AGX_EPOLICY;
        }
        ev6.no_block = 0;
        agx_jobsnap_take(g, &head, rec + sizeof head, i, hdr->pass_count);
        agx_gpu_render_job(g, ++r->job_n, ms, &hk, &res->job);
        s2 = res->job.s2_54; /* read by agx_gpu_render_job before the type-4 tail (F5 of review 2) */
        s1 = res->job.s1_70;
        res->s2_54 = s2;
        res->s1_70 = s1;
        if (!res->job.sent) {
            res->why = AGX_SUBMIT_WHY_SEND;
            res->failed_pass = i;
            agx_log(g->dev.os, "agx: submit: pass %u: not sent: status %d\n", i, (int)res->job.send_st);
            return res->job.send_st != AGX_OK ? res->job.send_st : AGX_EPOLICY;
        }
        refused = ev6.no_block;
        if (!res->job.done || s1 != 0 || s2 != 0 || refused || res->job.rec_after > 0 || res->job.new_faults != 0 || res->job.selfstop || res->job.user_fault || res->job.fault_stop)
            agx_rnd_rtm_dirty(r); /* RTMCAP (RtmZeroPass 0): a pass that did not end cleanly may have left the RTM in a state the next one must not see: it is zeroed again */
        if (s1 == 0 && s2 != 0) { /* the results cover S1+0x70 non-zero only (the monitor's recovery keys on it); S2+0x54 alone is not covered */
            latch(g, res, i, "S2+0x54 is set but S1+0x70 is not (not covered by the hardware results)");
            res->why = AGX_SUBMIT_WHY_PARTIAL;
        } else if (refused) {
            /* a refused growth request ("grown 0"): the firmware did a partial render with empty lists, the picture is WRONG, and without the level-1 recovery the next job hangs (the task notes: sets 343 / 79 /
             * 319 / 353, S1+0x70 1; the regression run's recovery completed 4 of 4, 2701..2719 us). A recovery after it is therefore the partial-render path below (no latch), then the job runs once more with growth
             * OFF (below). Without a counted partial render (S1+0x70 0) nothing covers the state: latched, no rerun (the monitor's own `render 4/5/6` re-runs then too: not proven on hardware, every refused job there
             * counted S1+0x70 >= 1) */
            res->why = AGX_SUBMIT_WHY_GROW_REFUSED;
            if (s1 == 0)
                latch(g, res, i, "a growth request was refused and no partial render was counted (S1+0x70 is 0): not covered by the hardware results");
        }
        if (refused) {
            res->grow_refused = 1;
            if (!r->grow_fallback) {
                r->grow_fallback = 1;
                res->grow_fallback_now = 1;
                agx_log(g->dev.os, "agx: submit: pass %u: a heap growth request was refused (no block left): this instance runs its following submissions with growth OFF "
                                   "(partial renders + recovery, the hardware-proven slow path)\n", i);
            }
        }
        if (!res->job.done && res->job.user_fault) { /* FAULTREC: the GPU MMU latched a page fault of this job's own user context and the firmware sent no type-4 event: the job is dead, not hung. It ends
                                                      * as a fault latch (the worker runs the level-2 recovery between requests, like TestInject 2), not as a hang: no dxgkrnl timeout, no TDR */
            if (!res->latched_now) {
                latch(g, res, i, "the job faulted in its own user context (GPU MMU fault, no type-4 event)");
                g->latch_pm = 0;
                g->latch_fault = 1;
            }
            res->user_fault = 1;
            res->why = AGX_SUBMIT_WHY_FAULT;
            res->failed_pass = i;
            agx_log(g->dev.os, "agx: submit: pass %u: FAULTREC: user context %u faulted at va 0x%llx; the job is killed, only this context is: its later submissions are refused\n", i, (unsigned)res->job.fault_ctx,
                    (unsigned long long)res->job.fault_va);
            return AGX_EIO;
        }
        if (!res->job.done && res->job.fault_stop) { /* FAULTREC3: a type-4 event and the firmware stopped itself during the job: a fault, not a hang. The same fault latch as the done-with-type-4 case below, so the worker
                                                      * recovers it between requests and dxgkrnl's timeout is not the one that finds a dead job */
            if (!res->latched_now) {
                latch(g, res, i, "the firmware stopped itself on a GPU fault during the job (type-4 event, no stamps)");
                g->latch_pm = 0;
                g->latch_fault = 1;
            }
            res->why = AGX_SUBMIT_WHY_FAULT;
            res->failed_pass = i;
            return AGX_EIO;
        }
        if (!res->job.done) { /* F4 of review 2: a job that never stamped leaves the GPU busy with it: the next kick would go to a busy GPU */
            if (!res->latched_now) {
                latch(g, res, i, "the job did not finish (no stamps in time)");
                g->latch_pm = 0;
                g->latch_hung = 1; /* M2R: a latch that this hang set alone (the submission refuses a latched device before any job: nothing else set it) may be cleared by a completed recovery (agx_gpu_hang_recover) */
            }
            if (res->why == AGX_SUBMIT_WHY_NONE)
                res->why = AGX_SUBMIT_WHY_HUNG;
            res->failed_pass = i;
            return AGX_ETIMEDOUT;
        }
        res->passes_done = i + 1;
        /* F4: a firmware type-4 event during the job, and a recovery that did not complete (rec_after > 0; agx_gpu_recover: 0 = the handshake completed), are not understood either.
         * They end the submission with an error and latch. AGX UNRESOLVED(type4-after-render): #1121 says a completed render can leave the firmware stopped (state 1) with a type-4
         * event; if that happens on a healthy render this path refuses every later submission, which is the safe side until it is understood. */
        if (res->job.rec_after > 0 || res->job.new_faults != 0 || res->job.selfstop) {
            if (!res->latched_now) {
                latch(g, res, i, res->job.rec_after > 0 ? "a type-4 event, and the recovery after it did not complete" : res->job.selfstop ? "the firmware is parked at REC_ST 1 after the job's stamps (KMDLATCH K2: no host ack)" : "a firmware type-4 event arrived during the job");
                g->latch_pm = 0;
                g->latch_fault = 1; /* TDRDISP: this fault alone set the latch: a completed level-2 recovery (agx_gpu_hang_recover) clears it */
            }
            if (res->job.selfstop)
                g->selfstop_k2++;
            if (res->why == AGX_SUBMIT_WHY_NONE) /* a partial-render indicator or no_block already named the reason */
                res->why = res->job.rec_after > 0 ? AGX_SUBMIT_WHY_RECOVERY : AGX_SUBMIT_WHY_FAULT;
            res->failed_pass = i;
            return AGX_EIO;
        }
        if (res->latched_now) {
            res->failed_pass = i;
            if (refused)
                return AGX_EIO;
            return i + 1 < hdr->pass_count ? AGX_EPOLICY : AGX_OK;
        }
        if (s1 != 0) { /* a partial render happened although the policy avoids them (growth service + headroom, agx_gpu_render_policy_driver): the first TA job after this one, in any context and queue, hangs without the level-1 recovery (hardware: the task notes, the task notes H1); the job itself succeeded */
            if (agx_gpu_partial_recover(g, s1, g->prec_obs) != AGX_PREC_DONE) {
                latch(g, res, i, "the level-1 recovery after the partial renders did not complete");
                res->why = AGX_SUBMIT_WHY_PARTIAL_REC;
                res->failed_pass = i;
                return AGX_EIO;
            }
            res->partial_renders += s1;
            res->recoveries++;
        }
        if (refused) {
            /* Merge of a feature branch (1bf00988, the monitor's heap-exhaustion fallback of `render 4/5/6`): the job whose growth request was refused completed, its partial render was recovered
             * (above): it runs ONCE more, now with growth OFF (the instance's fallback knobs, derive_knobs: GROW 0, TA_PMFLAG 0: no request, partial renders, the picture of the old default), and that run
             * is the result. Hardware (image 5f88d8e8, the task notes Part A): six million-triangle sets (343 79 337 319 347 353), each run 1 refused 1 of 47 requests, S1+0x70 1, recovery COMPLETE,
             * the re-run of the SAME staged job with the gate off completed with 20..27 partial renders + recovery and its picture PASSED against the macOS dump, twice per boot; regression of 394
             * sets: "fallback re-run completed in 6, hung in 0". dn-17r (our submit path, 00b9bbaf): the next submission of the same container with growth OFF: 20 partial renders, recovery, byte PASS. */
            if (rerun) { /* growth OFF cannot be refused again; a second refusal is not understood */
                latch(g, res, i, "a growth request was refused again in the re-run with growth OFF");
                res->failed_pass = i;
                return AGX_EIO;
            }
            rerun = 1;
            res->grow_rerun = 1;
            res->why = AGX_SUBMIT_WHY_NONE;
            agx_log(g->dev.os, "agx: submit: pass %u: growth refused: the target contents of this run are invalid; the pass runs once more with growth OFF (rerun after refused growth)\n", i);
            derive_knobs(r, &head, g->uma_reserve_fixed, g->chain_dep_ta); /* r->grow_fallback is set: GROW 0, TA_PMFLAG 0 */
            goto again;
        }
        if (rerun)
            agx_log(g->dev.os, "agx: submit: pass %u: rerun after refused growth: completed (%u partial render(s)%s): this run is the result\n", i, (unsigned)s1, s1 != 0 ? ", recovered" : "");
    }
    return AGX_OK;
}

/* ---- CHAIN stage 1 (RE-ANSWER-PERFPIPE.md section 2): the passes of a blob kicked one after the other, one wait ------------------------------------------------------------------------------------ */
/* The chained branch is taken only when ALL of these hold: ChainPasses is on (g->chain_passes >= 2), the instance has the slots (chain.n >= 2) and the blob fits them, the blob says
 * AGX_SUBMIT_FLAGS_CHAINOK, and the instance is in the plain process-submission state: no replay stage (rpl.pvm set: the WDDM path), no growth fallback, no KEEP_SCENE. Anything else is today's serial loop. */
/* RTMCAP: with ChainRtmCap the extra slots' RTMs are smaller than the instance's. Pass i of the blob lives in slot i, so it must fit that slot: its RTM layout need (agx_rnd_rtm_need, from the knobs pass_check derives) is compared with the
 * slot's RTM bytes BEFORE anything is kicked (review nit 1 of CHAIN stage 1: the check used to be in agx_rnd_prepare, after earlier passes had gone out). A pass that does not fit sends the whole blob down the serial path (slot 0's full RTM).
 * A pass that pass_check refuses is not this function's business: the chained path reports it as before. */
static _Bool chain_rtm_fits(struct agx_gpu *g, const uint8_t *blob, const agx_submit_hdr *hdr)
{
    struct agx_rnd *r = &g->rnd;

    for (unsigned i = 0; i < hdr->pass_count; i++) {
        agx_cmd_render head;
        struct agx_gpu_submit_res scratch = {0};
        const struct agx_ksm_buf *rb = agx_rnd_slot_buf_of(r, i, AGX_RB_RTM);
        uint64_t need = 0;

        if (rb == NULL || pass_check(g, i, blob + sizeof *hdr + (size_t)i * AGX_RENDER_REC_BYTES, &head, 1, &scratch) != AGX_OK)
            return 1;
        if (agx_rnd_rtm_need(r, &need) == AGX_OK && need <= rb->bytes)
            continue; /* fits; a need that cannot be computed is NOT taken as a fit (RTMCAP review: fail closed, the serial path runs the pass on slot 0's full RTM) */
        if (g->chain_rtm_serial++ < 8)
            agx_log(g->dev.os, "agx: chain: pass %u needs 0x%llx bytes of RTM, its slot has 0x%llx (ChainRtmCap): the blob runs one pass at a time (chain_rtm_serial %u)\n", i, (unsigned long long)need, (unsigned long long)rb->bytes,
                    (unsigned)g->chain_rtm_serial);
        return 0;
    }
    return 1;
}

static _Bool chain_eligible(struct agx_gpu *g, const uint8_t *blob, const agx_submit_hdr *hdr)
{
    const struct agx_rnd *r = &g->rnd;
    const _Bool fits = g->chain_passes >= 2 && r->chain.n >= 2 && !r->chain.unbound /* DWMCHAIN: slots the firmware has not been told about are not used */ && hdr->pass_count >= 2 && hdr->pass_count <= r->chain.n && (hdr->flags & AGX_SUBMIT_FLAGS_CHAINOK) && !(hdr->flags & AGX_SUBMIT_FLAGS_COMPUTE) &&
                       r->rpl.pvm != NULL && !r->grow_fallback && !kv(&r->rpl.cfg_pre, AGX_RK_KEEP_SCENE);

    if (fits && r->chain.busy != 0) { /* a slot whose kick may still be in the ring (no completed recovery since): never re-prepared; the blob runs one pass at a time */
        g->chain_busy_refused++;
        return 0;
    }
    if (fits && r->chain.rtm_cap != 0 && !chain_rtm_fits(g, blob, hdr))
        return 0;
    return fits;
}

/* a chain that ended in a refusal / latch after its first kick (a policy gap shows in agxlog -g) */
static void chain_abort_note(struct agx_gpu *g, unsigned pass, const char *what)
{
    g->chain_aborts++;
    agx_log(g->dev.os, "agx: chain: pass %u: %s: the chain ends here (no rerun inside a chain; chain_aborts %u)\n", pass, what, (unsigned)g->chain_aborts);
}

static agx_status submit_passes_chained(struct agx_gpu *g, const uint8_t *blob, const agx_submit_hdr *hdr, uint32_t ms, struct agx_gpu_submit_res *res)
{
    struct submit_ev6 ev6 = {0};
    struct agx_gpu_render_hooks hk = {0};
    struct agx_gpu_chain ch;
    struct agx_rnd *r = &g->rnd;
    const unsigned n = hdr->pass_count;
    unsigned kicked = 0, reached = 0;
    agx_status send_st = AGX_OK;
    _Bool any_s1 = 0, any_s2 = 0;

    hk.on_event6_done = submit_event6_done;
    hk.ctx = &ev6;
    /* a. every pass is checked before anything is kicked: a bad pass k leaves no pass in the ring (the earlier passes' buffers were not touched, nothing was sent) */
    for (unsigned i = 0; i < n; i++) {
        agx_cmd_render head;
        const agx_status pst = pass_check(g, i, blob + sizeof *hdr + (size_t)i * AGX_RENDER_REC_BYTES, &head, 1, res);

        if (pst != AGX_OK)
            return pst;
    }
    /* b. the DVFS guard, once for the chain */
    {
        struct agx_gpu_verdict first;
        unsigned gtries = 0;
        int gv = agx_gpu_dvfs_guard_retry(g, 0, &res->guard, &first, &gtries);

        if (gtries > 1) {
            agx_gpu_guard_log(g, "submit (first judgement)", &first);
            agx_log(g->dev.os, "agx: submit: chain: the DVFS guard %s after %u judgement(s)\n", gv == AGX_DVFS_OK ? "PASSED" : "kept refusing", gtries);
        }
        if (gv != AGX_DVFS_OK)
            agx_gpu_guard_log(g, "submit (last judgement)", &res->guard);
    }
    if (res->guard.v != AGX_DVFS_OK) {
        agx_log(g->dev.os, "agx: submit: chain: kick refused by the DVFS guard: %s (class %d), nothing was sent\n", res->guard.reason, res->guard.v);
        res->why = AGX_SUBMIT_WHY_GUARD;
        res->failed_pass = 0;
        return AGX_EPOLICY;
    }
    ev6.no_block = 0;
    agx_gpu_chain_begin(g, &ch, &hk);
    /* c. kick as you go: the GPU starts on pass 0 while the CPU prepares pass 1. Pass i lives in slot i (its own record pages, PM state, RTM, stream, HW-buffer ID); the TA kick lists the previous 3D (DEP_TA 1,
     * DEPT_TA 1 forced by pass_check), the 3D kick its own TA, both their own queue's previous entry: the GPU runs the passes strictly one after another, only the host round trip is gone */
    for (unsigned i = 0; i < n; i++) {
        const uint8_t *rec = blob + sizeof *hdr + (size_t)i * AGX_RENDER_REC_BYTES;
        agx_cmd_render head;
        agx_status st;

        if (pass_check(g, i, rec, &head, 1, res) != AGX_OK) { /* the user block and knobs of pass i again (a. left the last pass's; the checks passed there, the blob is the same copy) */
            send_st = AGX_EINVAL;
            if (kicked == 0)
                return AGX_EINVAL;
            break;
        }
        agx_jobsnap_take(g, &head, rec + sizeof head, i, n);
        st = agx_gpu_chain_kick(g, &ch, ++r->job_n, i);
        if (st != AGX_OK) {
            send_st = st;
            if (kicked == 0) {
                res->job.sent = 0;
                res->job.send_st = st;
                res->why = AGX_SUBMIT_WHY_SEND;
                res->failed_pass = 0;
                agx_rnd_rtm_dirty(r); /* RTMCAP review: slot 0 may have been prepared (its RTM zeroing recorded) and half kicked */
                agx_rnd_slot_select(r, 0);
                agx_log(g->dev.os, "agx: submit: chain: pass 0 not sent: status %d\n", (int)st);
                return st;
            }
            break;
        }
        kicked++;
    }
    /* d. one wait, for the last kicked pass's 3D stamp (event 6 of any slot is served inside it), e. then every slot's indicators, one selfstop read, one type-4 tail */
    agx_gpu_chain_wait(g, &ch, ms, &res->job);
    agx_rnd_slot_select(r, 0);
    g->chain_blobs++;
    g->chain_passes_run += kicked;
    res->s2_54 = res->job.s2_54;
    res->s1_70 = res->job.s1_70;
    for (unsigned i = 0; i < kicked; i++) {
        any_s1 |= ch.s1[i] != 0;
        any_s2 |= ch.s2[i] != 0;
        if (agx_gpu_chain_reached(g, i))
            reached = i + 1;
    }
    if (!res->job.done || any_s1 || any_s2 || ev6.no_block || res->job.rec_after > 0 || res->job.new_faults != 0 || res->job.selfstop || res->job.user_fault || res->job.fault_stop || kicked != n)
        agx_rnd_rtm_dirty(r); /* RTMCAP (RtmZeroPass 0): see submit_passes */
    if (res->job.done) {
        agx_rnd_chain_idle(r, ~0u); /* the last 3D stamp proves every earlier one: all kicked slots are free again (slot lifetime) */
        res->passes_done = kicked;
    } else {
        res->passes_done = reached;
        res->failed_pass = reached; /* the first pass whose 3D stamp was not reached */
    }
    /* f. failure rules, all ending in a latch, never a rerun. The order of the serial loop: a fault / hang first, then the type-4 kinds, then the partial-render indicators and refused growth */
    if (!res->job.done && res->job.user_fault) {
        if (!res->latched_now) {
            latch(g, res, res->failed_pass, "the chain faulted in its own user context (GPU MMU fault, no type-4 event)");
            g->latch_pm = 0;
            g->latch_fault = 1;
        }
        res->user_fault = 1;
        res->why = AGX_SUBMIT_WHY_FAULT;
        agx_log(g->dev.os, "agx: submit: chain pass %u of %u: FAULTREC: user context %u faulted at va 0x%llx; the chain is killed, only this context is: its later submissions are refused\n", res->failed_pass, n, (unsigned)res->job.fault_ctx,
                (unsigned long long)res->job.fault_va);
        chain_abort_note(g, res->failed_pass, "user-context fault");
        return AGX_EIO;
    }
    if (!res->job.done && res->job.fault_stop) {
        if (!res->latched_now) {
            latch(g, res, res->failed_pass, "the firmware stopped itself on a GPU fault during the chain (type-4 event, no stamps)");
            g->latch_pm = 0;
            g->latch_fault = 1;
        }
        res->why = AGX_SUBMIT_WHY_FAULT;
        chain_abort_note(g, res->failed_pass, "firmware stop on a fault");
        return AGX_EIO;
    }
    if (!res->job.done) {
        if (!res->latched_now) {
            latch(g, res, res->failed_pass, "the chain did not finish (no stamps in time)");
            g->latch_pm = 0;
            g->latch_hung = 1;
        }
        if (res->why == AGX_SUBMIT_WHY_NONE)
            res->why = AGX_SUBMIT_WHY_HUNG;
        chain_abort_note(g, res->failed_pass, "no stamps in time");
        return AGX_ETIMEDOUT;
    }
    if (res->job.rec_after > 0 || res->job.new_faults != 0 || res->job.selfstop) {
        if (!res->latched_now) {
            latch(g, res, kicked - 1, res->job.rec_after > 0 ? "a type-4 event, and the recovery after it did not complete" : res->job.selfstop ? "the firmware is parked at REC_ST 1 after the chain's stamps (KMDLATCH K2: no host ack)" : "a firmware type-4 event arrived during the chain");
            g->latch_pm = 0;
            g->latch_fault = 1;
        }
        if (res->job.selfstop)
            g->selfstop_k2++;
        res->why = res->job.rec_after > 0 ? AGX_SUBMIT_WHY_RECOVERY : AGX_SUBMIT_WHY_FAULT;
        res->failed_pass = kicked - 1;
        chain_abort_note(g, res->failed_pass, "type-4 event");
        return AGX_EIO;
    }
    if (ev6.no_block || any_s1 || any_s2) {
        /* a partial render (S1+0x70), a refused growth ("grown 0") or S2+0x54 in any pass: the first TA after a partial render hangs without the level-1 recovery (H1), and in a chain that TA is already queued behind this one;
         * there is no safe rerun inside a chain. The picture is wrong or the state is not covered: the level-2 recovery (the worker, between requests) ends it, every later submission is refused until it completed */
        for (unsigned i = 0; i < kicked; i++)
            if (ch.s1[i] != 0 || ch.s2[i] != 0) {
                res->failed_pass = i;
                break;
            }
        res->s2_54 = res->job.s2_54;
        res->s1_70 = res->job.s1_70;
        latch(g, res, res->failed_pass, ev6.no_block ? "a growth request was refused inside a chain (no block left)" : any_s1 ? "a partial render inside a chain (S1+0x70 != 0 in a slot)" : "S2+0x54 is set inside a chain (not covered by the hardware results)");
        if (ev6.no_block) {
            res->grow_refused = 1;
            res->why = AGX_SUBMIT_WHY_GROW_REFUSED;
        } else {
            res->why = AGX_SUBMIT_WHY_PARTIAL;
        }
        chain_abort_note(g, res->failed_pass, ev6.no_block ? "refused growth" : "partial render");
        return AGX_EIO;
    }
    if (send_st != AGX_OK) { /* a later pass could not be prepared / kicked (RTM too small, a doorbell failed): the passes before it completed above; the blob ends here without a latch */
        res->why = AGX_SUBMIT_WHY_SEND;
        res->failed_pass = kicked;
        res->job.send_st = send_st;
        agx_log(g->dev.os, "agx: submit: chain: pass %u not sent: status %d (%u earlier pass(es) completed)\n", kicked, (int)send_st, kicked);
        g->chain_aborts++;
        return send_st;
    }
    return AGX_OK;
}

/* CHAIN stage 1 TEST scaffold (hardware tests T3 / T3f of CHAIN.md; runtime knobs `agxlog -k ChainReplay=N` and `ChainReplayFault=K`, both default 0 = this function is never called, nothing changes, R8).
 * The UMD has no emitter of a multi-pass CHAINOK blob until stage 2, so the KMD builds one from what the UMD sends: a validated one-pass render blob (a range table behind the record is carried over unchanged) of an
 * instance that has chain slots becomes a blob of N = ChainReplay copies of that record with AGX_SUBMIT_FLAGS_CHAINOK set; the blob is validated again and the original is used when that fails. The same N-pass blob runs
 * serially (ChainPasses 0 / 1) or chained (ChainPasses >= N): the two must give the same image (T3), and with a bench whose pass is idempotent (clear + draw from the previous target) the same image as no knob at all.
 * ChainReplayFault = K (1-based, one shot) is used by agx_gpu_chain_kick. Never a default path. */
static uint8_t *chain_replay_expand(struct agx_gpu *g, const uint8_t *copy, size_t *len, const agx_submit_limits *lim, int mapped)
{
    agx_submit_hdr hdr;
    const size_t one = AGX_SUBMIT_SIZE(1);
    const uint32_t n = g->chain_replay;
    uint8_t *big;
    size_t tail, nl, i;

    agx_abi_copy(&hdr, copy, sizeof hdr);
    if (n < 2 || g->rnd.chain.n < 2 || g->rnd.chain.unbound || hdr.pass_count != 1 || (hdr.flags & AGX_SUBMIT_FLAGS_COMPUTE) || *len < one || n > g->rnd.chain.n) /* only an instance that has the slots (created with ChainPasses on): no other process is touched */
        return NULL;
    tail = *len - one;
    nl = AGX_SUBMIT_SIZE(n) + tail;
    big = (uint8_t *)agx_alloc_scratch(g->dev.os, nl);
    if (big == NULL)
        return NULL;
    agx_abi_copy(big, copy, sizeof hdr);
    for (i = 0; i < n; i++)
        agx_abi_copy(big + sizeof hdr + i * AGX_RENDER_REC_BYTES, copy + sizeof hdr, AGX_RENDER_REC_BYTES);
    agx_abi_copy(big + AGX_SUBMIT_SIZE(n), copy + one, tail);
    hdr.pass_count = n;
    hdr.total_size = (uint32_t)nl;
    hdr.flags |= AGX_SUBMIT_FLAGS_CHAINOK;
    agx_abi_copy(big, &hdr, sizeof hdr);
    if (nl > lim->max_total_size || nl > AGX_SUBMIT_PRIV_MAX || (mapped ? agx_submit_validate_mapped(big, nl, lim) : agx_submit_validate(big, nl, lim)) != AGX_SUBMIT_OK) {
        agx_log(g->dev.os, "agx: chain: ChainReplay %u: the expanded blob (%u bytes) does not validate: the original runs\n", (unsigned)n, (unsigned)nl);
        agx_free_scratch(g->dev.os, big, nl);
        return NULL;
    }
    g->chain_rep_blobs++;
    *len = nl;
    return big;
}

/* the body: runs on the instance that is g->rnd now (the device's own, or a submitter's swapped in by agx_gpu_submit_render_ctx) */
/* mapped = 1: the per-process (WDDM) path, whose virtual addresses are real mappings in 64 KB pages: the validator then also refuses a render target that shares such a page with the stream / state / shader ranges
 * (agx_submit_validate_mapped). 0 = the replay-staged paths (bare-metal monitor, agxsys), whose captured layouts place ranges at 16 KiB granularity: the plain validator. */
static agx_status submit_on_current(struct agx_gpu *g, const void *blob, size_t len, const agx_submit_limits *lim, uint32_t ms, struct agx_gpu_submit_res *res, int mapped)
{
    agx_submit_hdr hdr;
    uint8_t *copy;
    size_t alloc_len;
    agx_status st;

    *res = (struct agx_gpu_submit_res){0};
    res->vstatus = AGX_SUBMIT_OK;
    if (!g->ready || !g->ksm_on || !g->dm_done || !g->ksm.gpu_r6 || !g->rnd.allocated) {
        res->why = AGX_SUBMIT_WHY_NOT_READY;
        return AGX_EPOLICY;
    }
    (void)agx_gpu_selfstop_latch(g, "render submit"); /* KMDLATCH K2: a parked firmware is latched for the worker (never this submitter's fault), the check below refuses */
    if (g->partial_latched) {
        res->why = AGX_SUBMIT_WHY_LATCHED;
        agx_log(g->dev.os, "agx: submit refused: a partial render latched the state: AGX UNRESOLVED(partial-state), no submission runs until the next boot\n");
        return AGX_EPOLICY;
    }
    if (blob == NULL || lim == NULL || len < sizeof hdr || len > lim->max_total_size || len > AGX_SUBMIT_PRIV_MAX) {
        res->why = AGX_SUBMIT_WHY_BLOB;
        res->vstatus = blob == NULL || lim == NULL ? AGX_SUBMIT_E_NULL : AGX_SUBMIT_E_SIZE; /* what agx_submit_validate says, without reading a byte of an oversized blob */
        agx_log(g->dev.os, "agx: submit refused: blob %s\n", agx_submit_status_str(res->vstatus));
        return AGX_EINVAL;
    }
    copy = (uint8_t *)agx_alloc_scratch(g->dev.os, len); /* F9: pool memory under WDDM, not contiguous DMA memory */
    if (copy == NULL) {
        res->why = AGX_SUBMIT_WHY_NOMEM;
        return AGX_ENOMEM;
    }
    alloc_len = len;
    agx_abi_copy(copy, blob, len);
    res->vstatus = mapped ? agx_submit_validate_mapped(copy, len, lim) : agx_submit_validate(copy, len, lim);
    if (res->vstatus != AGX_SUBMIT_OK) {
        res->why = AGX_SUBMIT_WHY_BLOB;
        agx_log(g->dev.os, "agx: submit refused: blob %s (class %d)\n", agx_submit_status_str(res->vstatus), (int)res->vstatus);
        st = AGX_EINVAL;
        goto out;
    }
    agx_abi_copy(&hdr, copy, sizeof hdr);
    if (g->chain_replay >= 2) {   /* CHAIN stage 1 TEST knob (ChainReplay, default 0 = nothing below runs) */
        uint8_t *big = chain_replay_expand(g, copy, &len, lim, mapped);

        if (big != NULL) {
            agx_free_scratch(g->dev.os, copy, alloc_len);
            copy = big;
            alloc_len = len;
            agx_abi_copy(&hdr, copy, sizeof hdr);
        }
    }
    res->passes = hdr.pass_count;
    if (!g->rnd.rpl.on) {
        res->why = AGX_SUBMIT_WHY_NO_CONTEXT;
        agx_log(g->dev.os, "agx: submit refused: AGX UNRESOLVED(residency): no staged context (the core maps one replay-staged context; the WDDM path has a per-process one: agx_gpu_submit_render_proc with the process's extents, staged_range over p->vm; this entry point has none)\n");
        st = AGX_EUNRESOLVED;
        goto out;
    }
    if (!g->rnd.queues) { /* dropped by a recovery of an earlier job (level 2): register the queues again */
        uint32_t ev = 0, dr = 0, steps = 0;

        st = agx_gpu_render_queues(g, ms, &ev, &dr, &steps);
        if (st == AGX_OK && !g->rnd.queues)
            st = AGX_ETIMEDOUT;
        if (st != AGX_OK) {
            res->why = AGX_SUBMIT_WHY_QUEUES;
            goto out;
        }
    }
    st = chain_eligible(g, copy, &hdr) ? submit_passes_chained(g, copy, &hdr, ms, res) : submit_passes(g, copy, &hdr, ms, res);
out:
    agx_free_scratch(g->dev.os, copy, alloc_len);
    return st;
}

/* U2: the submission of one submitter. The instance (struct agx_gpu_rctx: its user context, its buffers in the context-0 + user-context mapping of the task notes, its queue pair, its staged
 * replay segments) is swapped into g->rnd for the whole submission, so every check above (staged_range, the user-block address words, the target) is made against the segments staged in THAT
 * context, and the job runs on its queues; the kick queues stay mapped in context 0 only (agx_rnd_alloc). rc == NULL = the device's own instance, as before U2. The latch and the recovery
 * are device-wide (g->partial_latched). One submission at a time per device: the caller serialises (the WDDM glue's submit_busy, the monitor's single command loop). */
agx_status agx_gpu_submit_render_ctx(struct agx_gpu *g, struct agx_gpu_rctx *rc, const void *blob, size_t len, const agx_submit_limits *lim, uint32_t ms, struct agx_gpu_submit_res *res)
{
    agx_status st;

    if (rc == NULL)
        return submit_on_current(g, blob, len, lim, ms, res, 0);
    if (!rc->ready) { /* created, channels completed (agx_gpu_rctx_create), not destroyed */
        *res = (struct agx_gpu_submit_res){0};
        res->vstatus = AGX_SUBMIT_OK;
        res->why = AGX_SUBMIT_WHY_NOT_READY;
        return AGX_EPOLICY;
    }
    agx_gpu_rctx_enter(g, rc);
    st = submit_on_current(g, blob, len, lim, ms, res, 0);
    agx_gpu_rctx_leave(g, rc);
    return st;
}

agx_status agx_gpu_submit_render(struct agx_gpu *g, const void *blob, size_t len, const agx_submit_limits *lim, uint32_t ms, struct agx_gpu_submit_res *res)
{
    return agx_gpu_submit_render_ctx(g, NULL, blob, len, lim, ms, res);
}

/* ---- M2: a WDDM process's own memory as the staged view --------------------------------------------------------------------------------------------------- */
/* DWMSEG.md: the process path has no staged segment list. Up to agx-int18 the extents were folded into AGX_RPL_MAXSEG (40) VA runs, a table sized for the replay stage; a process with more VA-disjoint
 * runs (DWM: one per shared surface of the swapchain window, each with a 64 KiB gap, plus the VidMm-chosen VAs) was refused before the firmware (why STAGE, 110: fences 7-48). The GPU walks the
 * process's own tables; the KMD only checks that a job's ranges and address words lie in what those tables hold (agx_vmap_covers_gpu over the extent list). */

/* PERF.md: one call of the cache hook, timed (res->c0_* / c1_*), with the byte count it was handed */
static void cache_phase(struct agx_gpu *g, agx_gpu_cache_fn cache, void *cache_ctx, const struct agx_vmap_ext *e, unsigned n, int phase, struct agx_gpu_submit_res *res)
{
    uint64_t b = 0, k0, k1;

    for (unsigned i = 0; i < n; i++)
        b += e[i].bytes;
    k0 = agx_now_ticks(g->dev.os);
    if (n != 0)
        cache(cache_ctx, e, n, phase);
    k1 = agx_now_ticks(g->dev.os);
    if (phase == 0) {
        res->c0_k0 = k0;
        res->c0_k1 = k1;
        res->c0_bytes = b;
    } else {
        res->c1_k0 = k0;
        res->c1_k1 = k1;
        res->c1_bytes = b;
    }
}

/* the extent that holds x, or NULL (m sorted by va, no overlaps) */
static const struct agx_vmap_ext *vmap_at(const struct agx_vmap *m, uint64_t x)
{
    unsigned lo = 0, hi = m->n;

    while (lo < hi) {
        const unsigned mid = lo + (hi - lo) / 2;

        if (m->e[mid].va <= x)
            lo = mid + 1;
        else
            hi = mid;
    }
    if (lo == 0 || x - m->e[lo - 1].va >= m->e[lo - 1].bytes)
        return NULL;
    return &m->e[lo - 1];
}

_Bool agx_vmap_covers_gpu(const struct agx_vmap *m, uint64_t va, uint64_t bytes)
{
    uint64_t cur = va, end;

    if (m == NULL)
        return 0;
    if (bytes == 0)
        return 1;
    if (bytes > UINT64_MAX - va)
        return 0;
    end = va + bytes;
    while (cur < end) {
        const struct agx_vmap_ext *e = vmap_at(m, cur);

        if (e != NULL) {
            cur = e->va + e->bytes;
            continue;
        }
        if (cur < AGX_M2_LOW_LIMIT) { /* a low VA: written there from an extent of the alias window (only one that lies wholly inside it) */
            e = vmap_at(m, cur + AGX_M2_LOW_ALIAS_BASE);
            if (e != NULL && agx_m2_in_alias(e->va, e->bytes)) {
                cur = agx_m2_alias_to_low(e->va) + e->bytes;
                continue;
            }
        }
        return 0;
    }
    return 1;
}

int agx_vmap_clip(const struct agx_vmap_ext *e, unsigned n, uint64_t va, uint64_t size, struct agx_vmap_ext *out, unsigned cap)
{
    unsigned k = 0;
    const uint64_t end = va + size;

    if (size == 0 || end < va)
        return 0;
    for (unsigned i = 0; i < n; i++) {
        const uint64_t b = e[i].va > va ? e[i].va : va, x = e[i].va + e[i].bytes < end ? e[i].va + e[i].bytes : end;

        if (b >= x)
            continue;
        if (k == cap)
            return -1;
        out[k].va = b;
        out[k].pa = e[i].pa + (b - e[i].va);
        out[k].bytes = x - b;
        out[k].nocpu = e[i].nocpu;
        out[k].pad = 0;
        k++;
    }
    return (int)k;
}


/* INTEGRATION.md 029 (PERF.md item 3): the cache phase of a render blob with a range table (CacheScope bit 1). whole = 0: the parts of the extents inside the ranges (phase 0, the CPU-written ranges);
 * whole = 1: every extent that overlaps a range, whole (phase 1: a target's tag plane lies behind its data plane, AGX UNRESOLVED(compressed-extent), so the allocation's extent is taken). A range below
 * the low window limit is also looked up at its alias VA (AGX_LOW_VA_ALIAS_BASE: the UMD maps the low pools there, MEMORY-MODEL.md section 4). The hook is called once per piece. */
static void cache_ranges_phase(struct agx_gpu *g, agx_gpu_cache_fn cache, void *cache_ctx, const struct agx_vmap *vm, const agx_va_range *rg, unsigned nr, _Bool whole, int phase,
                               struct agx_gpu_submit_res *res)
{
    uint64_t b = 0, k0, k1;

    k0 = agx_now_ticks(g->dev.os);
    for (unsigned i = 0; i < vm->n; i++) {
        const struct agx_vmap_ext *e = &vm->e[i];

        for (unsigned j = 0; j < nr; j++) {
            for (unsigned al = 0; al < 2; al++) {
                uint64_t va = rg[j].va, end;

                if (al) {
                    if (va >= AGX_LOW_VA_LIMIT)
                        break;
                    va += AGX_LOW_VA_ALIAS_BASE;
                }
                end = va + rg[j].size;
                {
                    const uint64_t lo = e->va > va ? e->va : va, hi = e->va + e->bytes < end ? e->va + e->bytes : end;
                    struct agx_vmap_ext piece;

                    if (lo >= hi)
                        continue;
                    if (whole)
                        piece = *e;
                    else {
                        piece.nocpu = e->nocpu;
                        piece.pad = 0;
                        piece.va = lo;
                        piece.pa = e->pa + (lo - e->va);
                        piece.bytes = hi - lo;
                    }
                    cache(cache_ctx, &piece, 1, phase);
                    b += piece.bytes;
                    if (whole)
                        goto next_extent;
                }
            }
        }
next_extent:;
    }
    k1 = agx_now_ticks(g->dev.os);
    if (phase == 0) {
        res->c0_k0 = k0;
        res->c0_k1 = k1;
        res->c0_bytes = b;
    } else {
        res->c1_k0 = k0;
        res->c1_k1 = k1;
        res->c1_bytes = b;
    }
}

/* the range table of a render blob and the colour targets of its records, for cache_ranges_phase: 1 and clean[0..*nc), inval[0..*ni) (targets first), or 0 (no table: the caller keeps the full phases) */
static int blob_cache_ranges(const void *blob, size_t len, agx_va_range *clean, unsigned *nc, agx_va_range *inval, unsigned *ni, unsigned cap)
{
    agx_cache_ranges t;
    const unsigned char *ent;
    agx_submit_hdr h;
    unsigned k = 0;

    if (!agx_submit_get_ranges(blob, len, &t, &ent))
        return 0;
    agx_abi_copy(&h, blob, sizeof h);
    if (h.pass_count > AGX_SUBMIT_MAX_PASSES || t.nclean > cap || h.pass_count + t.ninval > cap)
        return 0;
    for (unsigned i = 0; i < t.nclean; i++)
        agx_abi_copy(&clean[i], ent + (size_t)i * sizeof clean[0], sizeof clean[0]);
    for (unsigned i = 0; i < h.pass_count; i++) {
        agx_cmd_render r;

        agx_abi_copy(&r, (const unsigned char *)blob + sizeof h + (size_t)i * AGX_RENDER_REC_BYTES, sizeof r);
        if (r.color.va == 0 || r.color.size_bytes == 0 || r.color.size_bytes > 0xffffffffull)
            continue;
        inval[k].va = r.color.va;
        inval[k].size = (uint32_t)r.color.size_bytes;
        inval[k].mbz = 0;
        k++;
    }
    for (unsigned i = 0; i < t.ninval; i++)
        agx_abi_copy(&inval[k++], ent + (size_t)(t.nclean + i) * sizeof inval[0], sizeof inval[0]);
    *nc = t.nclean;
    *ni = k;
    return 1;
}

static agx_status submit_proc_current(struct agx_gpu *g, const struct agx_vmap *vm, agx_gpu_cache_fn cache, void *cache_ctx, const void *blob, size_t len, const agx_submit_limits *lim, uint32_t ms,
                                      struct agx_gpu_submit_res *res)
{
    struct agx_rnd *r = &g->rnd;
    agx_status st;

    if (vm->n == 0) {
        *res = (struct agx_gpu_submit_res){0};
        res->vstatus = AGX_SUBMIT_OK;
        res->why = AGX_SUBMIT_WHY_STAGE;
        agx_log(g->dev.os, "agx: submit refused: the process has 0 mapped extent(s): nothing is mapped\n");
        return AGX_EUNRESOLVED;
    }
    if (r->rpl.on) { /* a replay-staged instance (the monitor's / agxsys's): this path does not mix with it */
        *res = (struct agx_gpu_submit_res){0};
        res->why = AGX_SUBMIT_WHY_STAGE;
        agx_log(g->dev.os, "agx: submit refused: the instance holds a replay stage\n");
        return AGX_EPOLICY;
    }
    if (!r->rpl.ext_pre_ok) {
        r->rpl.cfg_pre = r->cfg;
        r->rpl.cfg_post = (struct agx_rnd_cfg){0};
        r->rpl.ext_pre_ok = 1;
    }
    r->rpl.pvm = vm; /* the range checks ask the process's extents (no segment list) */
    r->rpl.nseg = 0;
    r->rpl.stage = NULL;
    r->rpl.stage_pa = 0;
    r->rpl.stage_bytes = 0;
    r->rpl.rt_off = 0;
    r->rpl.rt_bytes = 0; /* no replay target: the target of every record is the one it names (checked against the staged view) */
    r->rpl.rt_gpu = 0;
    r->rpl.npre = 0;
    r->rpl.arena = 0;
    r->rpl.on = 1;
    {   /* INTEGRATION.md 029: with CacheScope bit 1 and a valid range table the phases cover the UMD's ranges and the targets; the blob is validated in full by submit_on_current below (a refused
         * blob ran a narrower clean, nothing else) */
        agx_va_range clean[AGX_SUBMIT_MAX_RANGES], inval[AGX_SUBMIT_MAX_RANGES + AGX_SUBMIT_MAX_PASSES];
        unsigned nc = 0, ni = 0;
        const _Bool scoped = (g->cache_scope & 2u) && len <= AGX_SUBMIT_PRIV_MAX && blob_cache_ranges(blob, len, clean, &nc, inval, &ni, AGX_SUBMIT_MAX_RANGES + AGX_SUBMIT_MAX_PASSES);

        if (cache != NULL) {
            if (scoped)
                cache_ranges_phase(g, cache, cache_ctx, vm, clean, nc, 0, 0, res);
            else
                cache_phase(g, cache, cache_ctx, vm->e, vm->n, 0, res);
        }
        {
            const uint64_t c0k0 = res->c0_k0, c0k1 = res->c0_k1, c0b = res->c0_bytes;

            st = submit_on_current(g, blob, len, lim, ms, res, 1); /* it clears *res first */
            res->c0_k0 = c0k0;
            res->c0_k1 = c0k1;
            res->c0_bytes = c0b;
            res->scoped = scoped;
        }
        if (cache != NULL) {
            agx_submit_hdr hh;
            _Bool defer = 0;

            if (scoped && st == AGX_OK && (g->cache_scope & 4u) && len >= sizeof hh) {   /* PERF.md section 8: the UMD settles the targets before the CPU touches them */
                agx_abi_copy(&hh, blob, sizeof hh);
                defer = (hh.flags & AGX_SUBMIT_FLAGS_INVAL_DEFER) != 0;
            }
            if (scoped && st == AGX_OK)
                cache_ranges_phase(g, cache, cache_ctx, vm, inval, ni, 1, defer ? 2 : 1, res);
            else
                cache_phase(g, cache, cache_ctx, vm->e, vm->n, 1, res);   /* a failed / hung job: everything, as before */
            res->deferred = defer;
        }
    }
    r->cfg = r->rpl.cfg_pre; /* the knobs the instance had before the user block's were derived */
    r->rpl.on = 0;
    r->rpl.nseg = 0;
    r->rpl.pvm = NULL;
    return st;
}

/* ICACHE.md: the USC instruction cache. A process rewrites its program pool in place: the UMD places every pool at a fixed VA per scene and the kmt hands the
 * parked allocation (same VA, same pages) back, so cbv's vertex program lands on the bytes size256's program had a job earlier, in the same user context, with
 * no paging operation the KMD could see (M2-PREP 43-46). macOS's tool for code changed in place is AGXDeviceUserClient::invalidateICache(_AGXUSCICacheInvalidate)
 * (27.3 kext, selector 0x110 = 0x100 + table index 16 of the 0x30-byte dispatch entries at kext, struct in 8 bytes): devctl 0x33,
 * payload +4 = table[type] (type 0, 1, 2 -> 2, 0, 1, kext), +8 = u64 of the GPU task's +0x230 = the UAT context id that
 * AGXSecureGart::registerContextID gave AGXUAT::setClientContextID (the TTBAT slot / ASID; ours: rc->ctx), flags 2 (wait). AGXFirmware::submitDeviceControl
 * bumps the power-assert cookie for 0x33 (agx_gpu_devctl_send); int-008 did not, and the firmware consumed the records without the invalidate taking effect.
 * Sent for all three type values (the type meaning is not in the user driver: AGXMetalG17X never calls selector 0x110), each waited (20 ms cap), before every user
 * job of the context (the KMD cannot see the CPU's in-place rewrite), unless g->icache_inv_off. Logged: the first 8 results. */
void agx_gpu_icache_invalidate(struct agx_gpu *g, unsigned ctx)
{
    static const uint32_t fwtype[3] = {2, 0, 1};

    if (g == NULL || g->icache_inv_off)
        return;
    for (unsigned i = 0; i < 3; i++) {
        agx_devctl_entry de = {.opcode = AGX_DC_INVALIDATE_ICACHE};
        const uint64_t c = ctx;
        uint32_t waited = 0;
        agx_status st;

        for (unsigned b = 0; b < 4; b++)
            de.payload[b] = (uint8_t)(fwtype[i] >> (8 * b)); /* +4 */
        for (unsigned b = 0; b < 8; b++)
            de.payload[4 + b] = (uint8_t)(c >> (8 * b)); /* +8, u64 */
        st = agx_gpu_devctl_send(g, &de, g->icache_wait_last && i < 2 ? 0u : 20000u, &waited); /* IcacheInv 2: the read index passing the last entry means all three were consumed */
        if (st == AGX_OK)
            g->icache_inv_done++;
        else if (st == AGX_ETIMEDOUT)
            g->icache_inv_timeout++;
        else
            g->icache_inv_fail++;
        if (g->icache_inv_done + g->icache_inv_timeout + g->icache_inv_fail <= 8)
            agx_log(g->dev.os, "agx: icache invalidate (devctl 0x33) type %u ctx %u: %s after %u us (status %d, cookie bumps %u)\n", (unsigned)fwtype[i], ctx,
                    st == AGX_OK ? "done" : (st == AGX_ETIMEDOUT ? "NOT consumed" : "not sent"), (unsigned)waited, (int)st, (unsigned)g->pwr_cookie_bumps);
        if (st != AGX_OK && st != AGX_ETIMEDOUT)
            return;
    }
}

_Bool agx_gpu_icache_skip(const struct agx_gpu *g, const void *blob, size_t len)
{
    agx_submit_hdr hh;

    if (g == NULL || !g->icache_skip_same || blob == NULL || len < sizeof hh)
        return 0;
    agx_abi_copy(&hh, blob, sizeof hh);
    return (hh.flags & AGX_SUBMIT_FLAGS_CODE_SAME) && !(hh.flags & AGX_SUBMIT_FLAGS_COMPUTE);
}

agx_status agx_gpu_submit_render_proc(struct agx_gpu *g, struct agx_gpu_rctx *rc, const struct agx_vmap *vm, agx_gpu_cache_fn cache, void *cache_ctx, const void *blob, size_t len, const agx_submit_limits *lim,
                                      uint32_t ms, struct agx_gpu_submit_res *res)
{
    agx_status st;

    if (vm == NULL || res == NULL) {
        if (res != NULL) {
            *res = (struct agx_gpu_submit_res){0};
            res->why = AGX_SUBMIT_WHY_NO_CONTEXT;
        }
        return AGX_EINVAL;
    }
    if (rc == NULL) /* the device's own instance, as agx_gpu_submit_render */
        return submit_proc_current(g, vm, cache, cache_ctx, blob, len, lim, ms, res);
    if (!rc->ready) {
        *res = (struct agx_gpu_submit_res){0};
        res->vstatus = AGX_SUBMIT_OK;
        res->why = AGX_SUBMIT_WHY_NOT_READY;
        return AGX_EPOLICY;
    }
    {   /* PERF.md section 8 (IcacheSkip): the UMD says the program memory is the previous job's, byte for byte, in the same allocations: nothing was rewritten in place (ICACHE.md) */
        const _Bool same = agx_gpu_icache_skip(g, blob, len);

        g->ic_k0 = g->ic_k1 = 0;
        if (same) {
            g->icache_skipped++;
        } else {
            g->ic_k0 = agx_now_ticks(g->dev.os);
            agx_gpu_icache_invalidate(g, rc->ctx);
            g->ic_k1 = agx_now_ticks(g->dev.os);
        }
    }
    agx_gpu_rctx_enter(g, rc);
    g->js_owner = rc->ctx; /* SECFIX1 F9: the job stamps of this submission belong to this process's context */
    st = submit_proc_current(g, vm, cache, cache_ctx, blob, len, lim, ms, res);
    g->js_owner = 0;
    agx_gpu_rctx_leave(g, rc);
    return st;
}

/* ---- COMPUTE.md: one compute launch of a process, in the user context of its render instance ----------------------------------------------------------- */
/* The attribution + latch of a compute job that a fault ended, after the recovery has run (so g->fsnap is this episode's when taken moved): kill only the context the snapshot names (res->user_fault; the
 * glue kills the submitter's process only when it is the one), then hand the rest to the latch worker. Shared by the LOST case and KMDLATCH K1. */
static void compute_fault_latch(struct agx_gpu *g, struct agx_gpu_rctx *rc, struct agx_gpu_submit_res *res, uint32_t snap0, const char *tag, const char *what)
{
    struct agx_mmu_fault m = {0};
    const _Bool fresh = g->fsnap.valid && g->fsnap.taken != snap0;
    const _Bool dec = fresh && agx_mmu_fault_decode(g->fsnap.st, g->fsnap.aw, &m);
    const _Bool attributed = dec && !g->user_fault_off && m.f22_17 == rc->ctx;

    if (attributed) {
        res->user_fault = 1;
        res->job.fault_ctx = m.f22_17;
        res->job.fault_va = m.addr;
    }
    agx_log(g->dev.os, "agx: CWAIT: %s ctx %u attributed %u (snap fresh %u ctx %u va 0x%llx st 0x%llx) user_fault_off %u -> latch_fault\n", tag, (unsigned)rc->ctx, (unsigned)attributed, (unsigned)fresh,
            dec ? (unsigned)m.f22_17 : 0u, dec ? (unsigned long long)m.addr : 0ull, fresh ? (unsigned long long)g->fsnap.st : 0ull, (unsigned)g->user_fault_off);
    /* required, not cosmetic: only agx_gpu_hang_recover clears fwr.restart_latched and re-registers every pool instance; this path's own recovery reset only rc and g->rnd */
    latch(g, res, 0, what);
    g->latch_pm = 0;
    g->latch_fault = 1;
}

struct compute_ev {
    _Bool recovered;
};

static void compute_on_recovered(void *ctx, _Bool resend)
{
    (void)resend;
    ((struct compute_ev *)ctx)->recovered = 1;
}

/* The blob is one agx_cmd_compute (AGX_SUBMIT_FLAGS_COMPUTE), or a chain of 2..AGX_CS_RING (AGX_SUBMIT_FLAGS_CHAIN, PERF.md section 6: every record checked, ONE job from record 0, whose control stream the UMD wrote to launch them all). No render instance is swapped in: the job needs the user context rc->ctx (its tables hold the process's mappings, the same ones the render
 * jobs of rc use) and the KSM's kick queue only. Order of the steps: refuse (not ready / latched / blob / staging / ranges / guard) -> cache clean -> user context selected -> job with the recovery and the
 * single resend of agx_gpu_compute_run -> context 0 selected again -> cache invalidate. After a recovery (level 2 drops the render-side registration) the instance's queues are registered again on its
 * next render. DONE with a counted fault, LOST: AGX_EIO, why FAULT; no stamp: AGX_ETIMEDOUT, why HUNG (the caller reports it as hung, dxgkrnl's TDR decides). */
agx_status agx_gpu_submit_compute_proc(struct agx_gpu *g, struct agx_gpu_rctx *rc, const struct agx_vmap *vm, agx_gpu_cache_fn cache, void *cache_ctx, const void *blob, size_t len, const agx_submit_limits *lim,
                                       uint32_t ms, struct agx_gpu_submit_res *res)
{
    agx_submit_hdr hdr;
    agx_cmd_compute rec;
    agx_va_range csr[AGX_CS_RING]; /* PERF.md section 6: the CS buffers of a chain (record 0 = the job's control stream) */
    agx_va_range sc_clean[AGX_SUBMIT_MAX_RANGES + AGX_CS_RING], sc_inval[AGX_SUBMIT_MAX_RANGES]; /* PERF.md section 7: the compute scope table (+ the CS buffers) */
    unsigned sc_nc = 0, sc_ni = 0;
    _Bool scoped = 0;
    unsigned nrec = 1;
    uint8_t *copy;
    struct agx_gpu_compute_res cr = {0};
    struct agx_gpu_compute_hooks hk = {0};
    struct compute_ev ev = {0};
    _Bool retried = 0;
    uint32_t snap0;
    enum agx_gpu_job_outcome out;

    if (res == NULL)
        return AGX_EINVAL;
    *res = (struct agx_gpu_submit_res){0};
    res->vstatus = AGX_SUBMIT_OK;
    if (vm == NULL || rc == NULL || g == NULL) {
        res->why = AGX_SUBMIT_WHY_NO_CONTEXT;
        return AGX_EINVAL;
    }
    if (!rc->ready || !g->ready || !g->ksm_on || !g->dm_done || !g->ksm.gpu_r6 || !g->ksm.gen_layout || !agx_gpu_ctx_ready(g, rc->ctx)) {
        res->why = AGX_SUBMIT_WHY_NOT_READY;
        return AGX_EPOLICY;
    }
    (void)agx_gpu_selfstop_latch(g, "compute submit"); /* KMDLATCH K2 */
    if (g->partial_latched) {
        res->why = AGX_SUBMIT_WHY_LATCHED;
        agx_log(g->dev.os, "agx: compute submit refused: a partial render latched the state: AGX UNRESOLVED(partial-state)\n");
        return AGX_EPOLICY;
    }
    if (blob == NULL || lim == NULL || len < AGX_SUBMIT_COMPUTE_SIZE || len > AGX_SUBMIT_COMPUTE_SIZE_N(AGX_CS_RING) + AGX_SUBMIT_RANGES_BYTES(AGX_SUBMIT_MAX_RANGES)) {
        res->why = AGX_SUBMIT_WHY_BLOB;
        res->vstatus = blob == NULL || lim == NULL ? AGX_SUBMIT_E_NULL : AGX_SUBMIT_E_SIZE;
        agx_log(g->dev.os, "agx: compute submit refused: blob %s\n", agx_submit_status_str(res->vstatus));
        return AGX_EINVAL;
    }
    copy = (uint8_t *)agx_alloc_scratch(g->dev.os, len);
    if (copy == NULL) {
        res->why = AGX_SUBMIT_WHY_NOMEM;
        return AGX_ENOMEM;
    }
    agx_abi_copy(copy, blob, len);
    res->vstatus = agx_submit_validate_mapped(copy, len, lim);
    agx_abi_copy(&hdr, copy, sizeof hdr);
    agx_abi_copy(&rec, copy + sizeof hdr, sizeof rec);
    if (res->vstatus != AGX_SUBMIT_OK || !(hdr.flags & AGX_SUBMIT_FLAGS_COMPUTE)) {
        agx_free_scratch(g->dev.os, copy, len);
        res->why = AGX_SUBMIT_WHY_BLOB;
        agx_log(g->dev.os, "agx: compute submit refused: blob %s (class %d)%s\n", agx_submit_status_str(res->vstatus), (int)res->vstatus, res->vstatus == AGX_SUBMIT_OK ? ": not a compute blob" : "");
        return AGX_EINVAL;
    }
    if (hdr.flags & AGX_SUBMIT_FLAGS_CHAIN) /* validated: 2..AGX_CS_RING records */
        nrec = hdr.pass_count;
    res->passes = nrec;
    if ((g->cache_scope & 1u) && (hdr.flags & AGX_SUBMIT_FLAGS_RANGES)) { /* PERF.md section 7: the compute cache scope table (validated above) */
        agx_cache_ranges t;
        const unsigned char *ent = NULL;

        if (agx_submit_get_ranges(copy, len, &t, &ent) && t.nclean <= AGX_SUBMIT_MAX_RANGES && t.ninval <= AGX_SUBMIT_MAX_RANGES) {
            for (unsigned i = 0; i < t.nclean; i++)
                agx_abi_copy(&sc_clean[i], ent + (size_t)i * sizeof sc_clean[0], sizeof sc_clean[0]);
            for (unsigned i = 0; i < t.ninval; i++)
                agx_abi_copy(&sc_inval[i], ent + (size_t)(t.nclean + i) * sizeof sc_inval[0], sizeof sc_inval[0]);
            sc_nc = t.nclean;
            sc_ni = t.ninval;
            scoped = 1;
        }
    }
    if (vm->n == 0) {
        agx_free_scratch(g->dev.os, copy, len);
        res->why = AGX_SUBMIT_WHY_STAGE;
        agx_log(g->dev.os, "agx: compute submit refused: the process has 0 mapped extent(s): nothing is mapped\n");
        return AGX_EUNRESOLVED;
    }
    {
        _Bool ok = 1;

        for (unsigned j = 0; ok && j < nrec; j++) { /* PERF.md section 6: every record of a chain, its CS buffer and data extents */
            agx_cmd_compute rj;

            agx_abi_copy(&rj, copy + sizeof hdr + (size_t)j * sizeof rj, sizeof rj);
            csr[j] = rj.cs;
            ok = agx_vmap_covers_gpu(vm, rj.cs.va, rj.cs.size);
            for (unsigned i = 0; ok && i < rj.ndata; i++)
                ok = agx_vmap_covers_gpu(vm, rj.data[i].va, rj.data[i].size);
        }
        agx_free_scratch(g->dev.os, copy, len);
        if (!ok)
            return refuse(g, res, AGX_SUBMIT_WHY_RANGE, 0, AGX_EINVAL, "the CS buffer or a data extent of the compute record is not in the mapped memory of the process");
    }
    {
        struct agx_gpu_verdict first;
        unsigned gtries = 0;
        int gv = agx_gpu_dvfs_guard_retry(g, 0, &res->guard, &first, &gtries);

        if (gtries > 1) {
            agx_gpu_guard_log(g, "compute submit (first judgement)", &first);
            agx_log(g->dev.os, "agx: compute submit: the DVFS guard %s after %u judgement(s)\n", gv == AGX_DVFS_OK ? "PASSED" : "kept refusing", gtries);
        }
        if (gv != AGX_DVFS_OK)
            agx_gpu_guard_log(g, "compute submit (last judgement)", &res->guard);
    }
    if (res->guard.v != AGX_DVFS_OK) {
        agx_log(g->dev.os, "agx: compute submit: kick refused by the DVFS guard: %s (class %d), nothing was sent\n", res->guard.reason, res->guard.v);
        res->why = AGX_SUBMIT_WHY_GUARD;
        return AGX_EPOLICY;
    }
    (void)agx_gpu_hw_config_once(g);
    if (cache != NULL) {
        struct agx_vmap_ext cs_ext[16];
        int ncs = -1;

        if ((g->cache_scope & 1u) && (hdr.flags & AGX_SUBMIT_FLAGS_CPU_CLEAN_EXCEPT_CS)) { /* PERF.md item 2: the CPU wrote only the CS buffer(s) since the last submission */
            ncs = 0;
            for (unsigned j = 0; j < nrec && ncs >= 0; j++) { /* a chain: the n CS buffers; more pieces than fit: the full clean */
                int m = agx_vmap_clip(vm->e, vm->n, csr[j].va, csr[j].size, cs_ext + ncs, (unsigned)(sizeof cs_ext / sizeof cs_ext[0]) - (unsigned)ncs);

                ncs = m < 0 ? -1 : ncs + m;
            }
        }
        if (ncs >= 0)
            cache_phase(g, cache, cache_ctx, cs_ext, (unsigned)ncs, 0, res);
        else if (scoped) {   /* PERF.md section 7: the CPU-written ranges of the table and the CS buffers */
            for (unsigned j = 0; j < nrec; j++)
                sc_clean[sc_nc + j] = csr[j];
            cache_ranges_phase(g, cache, cache_ctx, vm, sc_clean, sc_nc + nrec, 0, 0, res);
        } else
            cache_phase(g, cache, cache_ctx, vm->e, vm->n, 0, res);
    }
    agx_gpu_icache_invalidate(g, rc->ctx); /* ICACHE.md: compute programs are rewritten in place the same way */
    agx_gpu_ctx_select(g, rc->ctx);
    hk.on_recovered = compute_on_recovered;
    hk.ctx = &ev;
    snap0 = g->fsnap.taken;
    out = agx_gpu_compute_run_user(g, rc->ctx, &rec, ms, &hk, &retried, &cr);
    agx_gpu_ctx_select(g, 0);
    res->scoped = scoped;
    if (cache != NULL && !((g->cache_scope & 1u) && (hdr.flags & AGX_SUBMIT_FLAGS_NO_CPU_READ))) { /* PERF.md item 2: no CPU read before the next submission, whose phases cover it */
        if (scoped && out == AGX_GPU_JOB_DONE && !ev.recovered) /* PERF.md section 7: only what the jobs wrote (the UAV allocations the UMD listed); a failed job: everything */
            cache_ranges_phase(g, cache, cache_ctx, vm, sc_inval, sc_ni, 0, 1, res);
        else
            cache_phase(g, cache, cache_ctx, vm->e, vm->n, 1, res);
    }
    if (ev.recovered || out == AGX_GPU_JOB_LOST || out == AGX_GPU_JOB_HUNG_REAL) { /* the firmware reset dropped the render-side registration of the instance */
        rc->rnd.hw[0] = rc->rnd.hw[1] = 0;
        rc->rnd.queues = 0;
        agx_rnd_recovered(&rc->rnd); /* CHAIN stage 1: the recovery completed every kick of the instance */
    }
    res->steps_compute = cr.steps;
    switch (out) {
    case AGX_GPU_JOB_DONE:
        res->passes_done = nrec;
        if (cr.faulted) {
            res->why = AGX_SUBMIT_WHY_FAULT;
            agx_log(g->dev.os, "agx: compute submit: the job completed but a UAT fault was counted meanwhile\n");
            if (!g->selfstop_off && !g->fr3_off && !g->fw_crashed && agx_gpu_selfstop_wait(g, AGX_SELFSTOP_POLL_MS)) { /* KMDLATCH-REVIEW: nothing is sent to a crashed firmware (agx_gpu_hang_recover's rule) */
                /* KMDLATCH K1 (RE-ANSWER-DILIGENTLATCH.md 2b (a)): the stamp beat the type-4, the firmware is parked at REC_ST 1 and nothing would ever ack it (the compute wait ended on the stamp, not on the fault stop).
                 * Recover here, inline, so that g->fsnap is this episode's, then attribute and latch exactly as the LOST case does: only the context the snapshot names is killed */
                const int rrc = agx_gpu_recover(g, AGX_GPU_RECOVER_LEVEL, AGX_GPU_REC_AFTER_MS, NULL); /* KMDLATCH-REVIEW: in-job, inside the request dxgkrnl times (2 s): SECRF F1's bound, not the 3000 ms that cost two TDRs in P205-SEC */

                g->selfstop_k1++;
                rc->rnd.hw[0] = rc->rnd.hw[1] = 0; /* the firmware reset dropped the render-side registration of the instance */
                rc->rnd.queues = 0;
                agx_rnd_recovered(&rc->rnd);
                agx_log(g->dev.os, "agx: KMDLATCH K1: compute DONE with a counted fault and the firmware parked at REC_ST 1: inline level-%u recovery returned %d\n", (unsigned)AGX_GPU_RECOVER_LEVEL, rrc);
                compute_fault_latch(g, rc, res, snap0, "SELFSTOP", "a compute job completed while a GPU fault parked the firmware");
            }
            return AGX_EIO;
        }
        return AGX_OK;
    case AGX_GPU_JOB_NOT_SENT:
    case AGX_GPU_JOB_ABANDONED:
        res->why = AGX_SUBMIT_WHY_SEND;
        res->job.send_st = cr.send_st;
        agx_log(g->dev.os, "agx: compute submit: not sent: status %d\n", (int)cr.send_st);
        return cr.send_st != AGX_OK ? cr.send_st : AGX_EPOLICY;
    case AGX_GPU_JOB_LOST:
        res->why = AGX_SUBMIT_WHY_FAULT;
        agx_log(g->dev.os, "agx: compute submit: the job faulted in context %u and was lost, the GPU recovered (level %u)\n", (unsigned)rc->ctx, (unsigned)AGX_GPU_RECOVER_LEVEL);
        if (!g->fr3_off) /* FAULTREC3: attribute it from the record rec_fault_snap read inside that recovery (this episode's: taken moved), then hand the rest to the worker */
            compute_fault_latch(g, rc, res, snap0, "LOST", "a compute job was lost to a GPU fault");
        return AGX_EIO;
    default:
        res->why = AGX_SUBMIT_WHY_HUNG;
        agx_log(g->dev.os, "agx: compute submit: no stamp after %u ms (outcome %d)\n", (unsigned)cr.steps, (int)out);
        return AGX_ETIMEDOUT;
    }
}

/* ---- M2R: recovery of a hung job (TDR) ------------------------------------------------------------------------------------------------------------------ */
void agx_gpu_hang_recover(struct agx_gpu *g, struct agx_gpu_rctx_pool *pool, struct agx_gpu_hang_res *res)
{
    int rc;

    *res = (struct agx_gpu_hang_res){0};
    if (g == NULL || !g->ready || !g->ksm_on) {
        res->why = AGX_HANG_NOT_READY;
        return;
    }
    if (g->dev.sapt_fatal) { /* no reset of the hardware that sources the SAPT error is evidenced: refuse, do not continue */
        res->why = AGX_HANG_SAPT;
        return;
    }
    if (g->fw_crashed) { /* SECRF F1: the firmware crashed in an earlier ack: nothing is sent to it */
        res->why = AGX_HANG_FW_CRASHED;
        return;
    }
    res->state_before = agx_gpu_rec_u32(g, AGX_GPU_REC_ST);
    g->rec_pool = pool; /* FWREC2.md Q1: agx_gpu_recover releases the PB state of these slots too */
    rc = agx_gpu_recover(g, AGX_GPU_RECOVER_LEVEL, AGX_GPU_RECOVER_MS, NULL);
    g->rec_pool = NULL; /* level 2: the hang case of the compute path (agx_gpu_compute_run), hardware: hardware fact */
    res->rc = rc;
    if (rc != 0) {
        res->why = rc < 0 ? AGX_HANG_NOT_READY : rc == 2 ? AGX_HANG_FW_CRASHED : AGX_HANG_RECOVER_FAILED;
        agx_log(g->dev.os, "agx: hang recovery: agx_gpu_recover(level %u) returned %d (handshake state before %u): the firmware is NOT healthy, the latch stays\n", (unsigned)AGX_GPU_RECOVER_LEVEL, rc, (unsigned)res->state_before);
        return;
    }
    res->recovered = 1;
    /* ICACHE.md 3b: the type-4 GPURestart latch of the event rings (agx_fwring dispatch_event: type 6 / 9 requests are dropped while it is set, "the kext drops them after a type 4") belonged
     * to the episode this recovery ended; left set, every PM growth request of every later job of this driver instance is dropped and that job waits for memory forever */
    g->fwr.restart_latched = 0;
    g->fwr1.restart_latched = 0;
    /* the firmware reset dropped the render-side registration of EVERY instance, not only the one that is g->rnd now (agx_gpu_recover handles that one): the next submission of each runs its queue setup again */
    if (!g->rec_keep_queues) { /* FWREC.md Q4 experiment: RecKeepQueues keeps the registration (the kext re-sends nothing) */
        g->rnd.hw[0] = g->rnd.hw[1] = 0;
        g->rnd.queues = 0;
    }
    agx_rnd_recovered(&g->rnd); /* CHAIN stage 1: the completed recovery ended every kick of every chain (its walk completed the kick-ring entries): the slots may be prepared again */
    if (pool != NULL)
        for (unsigned i = 0; i < AGX_GPU_RCTX_SLOTS; i++)
            if (pool->state[i] == AGX_RSLOT_LIVE || pool->state[i] == AGX_RSLOT_PARKED || pool->state[i] == AGX_RSLOT_DYING)
                agx_rnd_recovered(&pool->rc[i].rnd);
    if (pool != NULL && !g->rec_keep_queues)
        for (unsigned i = 0; i < AGX_GPU_RCTX_SLOTS; i++)
            if (pool->state[i] == AGX_RSLOT_LIVE || pool->state[i] == AGX_RSLOT_PARKED) {
                pool->rc[i].rnd.hw[0] = pool->rc[i].rnd.hw[1] = 0;
                pool->rc[i].rnd.queues = 0;
                res->instances_reset++;
            }
    if (g->partial_latched && (g->latch_hung || g->latch_fault || g->latch_pm)) { /* every latch kind (SECS2 F3): a completed level-2 recovery cured the state it guarded */
        g->partial_latched = 0;
        g->latch_hung = 0;
        g->latch_fault = 0;
        g->latch_pm = 0;
        res->latch_cleared = 1;
    }
    agx_log(g->dev.os, "agx: hang recovery: level %u COMPLETE (handshake state before %u, %u instance(s) re-registered on next use, hang latch %s)\n", (unsigned)AGX_GPU_RECOVER_LEVEL, (unsigned)res->state_before, res->instances_reset,
            res->latch_cleared ? "cleared" : (g->partial_latched ? "KEPT (no kind set)" : "was not set"));
}
