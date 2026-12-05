// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* S13a: the first-light sequence of a kernel driver (core/agx_gpu_light.c) over the fake OS and the scripted firmware: device start with both roles, queue setup, one
 * compute job, one render job from a replay set, and the refused stop. The same shared functions the EL2 monitor calls (agx_gpu_*), the WDDM and agxsys glues call them
 * through agx_gpu_light_*. The scripted firmware (fake_fw.c, shared with tests/agx_el2_host) plays the RTKit side of both roles; what it does not model, a range-6 channel and
 * the stamps of a job, the udelay hook plays (the host's wait loop is where time passes). One boot per process: the tests run in order and share it. */
#include <inttypes.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "agx_test.h"
#include "agx_bank1.h"
#include "fake_fw.h"
#include "fake_os.h"
#include "agx_chan.h"
#include "agx_dvfs.h"
#include "agx_gpu_light.h"
#include "agx_gpu_submit.h"
#include "agx_submit.h"
#include "agx_handoff.h"
#include "agx_logbuf.h"
#include "agx_power.h"
#include "agx_regs.h"
#include "agx_render_replay.h"
#include "agx_rndjob.h"
#include "agx_fbc_view.h"
#include "agx_attach.h"
#include "agx_attach_rctx.h"
#include "../../win/gpu/agxumd/agx_user_seen.h"
#include "../agxumd_host/user_block_fill.h"

#define GFX AGX_GFX_WIN_BASE
#define ASC (GFX + AGX_OFF_ASC_GFX)
#define ASC1 (GFX + AGX_OFF_ASC_GFX1)
#define SHL2_PA 0x10bfff24000ULL
#define HANDOFF_PA 0x10bfff20000ULL
#define FWROOT_PA 0x10bfff28000ULL
#define TTBA 0x042fffeau
#define TTBAT_PA ((uint64_t)TTBA << 14)

static fake_os f;
static struct agx_gpu g;
static struct fake_fw f0, f1;
static uint64_t shl2_page[2048] __attribute__((aligned(0x4000)));
static uint64_t handoff_page[2048] __attribute__((aligned(0x4000)));
static uint64_t ttbat_page[2048] __attribute__((aligned(0x4000)));
static uint64_t fwroot_page[2048] __attribute__((aligned(0x4000)));
static struct agx_logbuf logbuf;
static uint8_t logpage[AGX_LOGBUF_PAGE] __attribute__((aligned(0x4000)));
#define LOGBUF_PA 0x10bfff40000ULL
static char logtext[65536];
static size_t loglen;
static _Bool booted;
static agx_status boot_st = AGX_EIO;

static void log_capture(agx_os *os, const char *fmt, ...)
{
    va_list ap;
    int n;

    (void)os;
    va_start(ap, fmt);
    n = vsnprintf(logtext + loglen, sizeof logtext - loglen, fmt, ap);
    va_end(ap);
    if (n > 0)
        loglen += (size_t)n < sizeof logtext - loglen ? (size_t)n : sizeof logtext - loglen - 1;
}

static void *page_map(agx_os *os, uint64_t pa, size_t bytes)
{
    (void)os;
    if (pa >= SHL2_PA && pa - SHL2_PA < 0x4000 && bytes <= 0x4000 - (pa - SHL2_PA))
        return (char *)shl2_page + (pa - SHL2_PA);
    if (pa >= HANDOFF_PA && pa - HANDOFF_PA < 0x4000 && bytes <= 0x4000 - (pa - HANDOFF_PA))
        return (char *)handoff_page + (pa - HANDOFF_PA);
    if (pa >= TTBAT_PA && pa - TTBAT_PA < 0x4000 && bytes <= 0x4000 - (pa - TTBAT_PA))
        return (char *)ttbat_page + (pa - TTBAT_PA);
    if (pa >= FWROOT_PA && pa - FWROOT_PA < 0x4000 && bytes <= 0x4000 - (pa - FWROOT_PA))
        return (char *)fwroot_page + (pa - FWROOT_PA);
    return fake_os_pa_to_va(&f, pa, bytes);
}

/* a PS word's actual field (7:4) follows its target field (3:0) at the next read */
static void ps_follows(fake_os *fo, uint64_t addr)
{
    if (addr == GFX + AGX_PMGR_PS_OFF_AFR || addr == GFX + AGX_PMGR_PS_OFF_GPX || addr == GFX + AGX_PMGR_PS_OFF_GFX) {
        uint32_t v = fake_os_get32(fo, addr);

        fake_os_set32(fo, addr, (v & ~0xf0u) | ((v & 0xf) << 4));
    }
}

/* what the scripted firmware does not model, played when the host waits */
static void (*fw_udelay)(fake_os *);
static enum { SCRIPT_NONE, SCRIPT_DM, SCRIPT_COMPUTE, SCRIPT_RENDER_Q, SCRIPT_RENDER, SCRIPT_RECOVER, SCRIPT_SUBMIT } script;
static uint32_t inject_s2_54, inject_s1_70; /* SCRIPT_SUBMIT: the partial-render indicators the "firmware" leaves in the PM state buffer */
static unsigned recoveries, recover_cycles = 1;
static _Bool fault_once;
static unsigned ev6_during_job; /* type-6 events counted while a SCRIPT_RENDER job runs */
static _Bool rec_clears; /* SCRIPT_SUBMIT: the firmware's reset (the answer to the host's recovery ack) clears the partial-render indicators */
static _Bool fw_stops; /* SCRIPT_SUBMIT: the firmware stops (state 1, count + 1) when the host's stop word is out (the host sets rtkit->trace while a recovery runs) */
static uint64_t inject_mmu_st, inject_mmu_aw; /* SCRIPT_SUBMIT: with submit_hang, the GPU MMU fault record that appears while the job runs (FAULTREC) */
static unsigned inject_mmu_after; /* ...from the Nth wait step of the job on */
static unsigned chain_slot_inject; /* CHAIN stage 1, SCRIPT_SUBMIT: slot k >= 1 gets S1+0x70 = 2 from the firmware (0 = none) */
static _Bool submit_hang, rec_deaf; /* SCRIPT_SUBMIT: the job never stamps; the firmware does not answer the host's recovery ack */
static _Bool fw_udelay_rerun_hang; /* SCRIPT_SUBMIT: once a recovery completed, the following job never stamps (the re-run after a refused growth hangs) */
/* FWREC.md: the firmware's recovery walk F:0xfc98 (F:0x10620..0x10778 -> F:0xf99c) of a host-requested recovery, played at the ack. For the render instance's TA and
 * 3D queues: pending = ((last submitted TS of the host table - first uncompleted TS) & (2^40 - 1)) + 1, every pending kick entry's +0x10 (command pointer) is read;
 * a 0 is the data abort at F:0xf9b8 (agx-int-110): the firmware never reaches state 3. fw_walk_first[]: the first uncompleted TS per queue (the hung job's) */
static _Bool fw_walks, fw_crashed;
static uint64_t fw_walk_first[2];
static unsigned fw_walked;
/* FWREC2.md Q1: the firmware's PB accounting (F:0xbfd8: a TA completion adds 1 to S1+0x14, a 3D completion adds 3D rec +0x2209 to S1+0x00) and the recovery's PB pause: a walk that
 * skips the 3D kick of a PB-bound job pauses the PB's TA queue (F:0xfc98 phase 1, reason 5); phase 2 right after the ack resumes it only when S1+0x14 == S1+0x00 (F:0x206b0),
 * else the queue stays paused and no later job of the instance stamps. fw_pb_seen_job: the job whose counters were added (once per job) */
static _Bool fw_pb_model, fw_pb_paused;
static uint32_t fw_pb_seen_job;

static void fw_pb_count(_Bool hung)
{
    volatile uint32_t *s1;

    if (!fw_pb_model || fw_pb_seen_job == g.rnd.job_n || g.rnd.b[AGX_RB_PMS].va == NULL)
        return;
    s1 = (volatile uint32_t *)((uint8_t *)g.rnd.b[AGX_RB_PMS].va + AGX_RND_PM_S1);
    fw_pb_seen_job = g.rnd.job_n;
    s1[0x14 / 4] += 1; /* the TA pass completed (a 3D-stage hang: psloop_hang) */
    if (!hung)
        s1[0] += (uint32_t)(g.rnd.cfg.set[AGX_RK_R3_2209] ? g.rnd.cfg.v[AGX_RK_R3_2209] : agx_rnd_knob_default(AGX_RK_R3_2209));
}

static void fw_pb_phase2(void)
{
    const volatile uint32_t *s1;

    if (!fw_pb_model || fw_walked == 0 || g.rnd.b[AGX_RB_PMS].va == NULL)
        return;
    s1 = (const volatile uint32_t *)((const uint8_t *)g.rnd.b[AGX_RB_PMS].va + AGX_RND_PM_S1);
    if (s1[0x14 / 4] != s1[0])
        fw_pb_paused = 1;
}

static uint32_t knob_q(unsigned id)
{
    return (uint32_t)(g.rnd.cfg.set[id] ? g.rnd.cfg.v[id] : agx_rnd_knob_default(id));
}

static _Bool fw_walk(void)
{
    for (unsigned i = 0; i < 2; i++) {
        const uint32_t q = knob_q(i ? AGX_RK_Q_3D : AGX_RK_Q_TA);
        const uint8_t *ring = g.rnd.b[i ? AGX_RB_KQ_3D : AGX_RB_KQ_TA].va;
        uint32_t valid = 0;
        uint64_t last = 0, n, ts = fw_walk_first[i];

        if (!agx_ksm_lsub_get(&g.dev, q, &valid, &last))
            return 0;
        n = ((last - ts) & 0xffffffffffull) + 1;
        for (uint64_t k = 0; k < n; k++, ts = (ts + 1) & 0xffffffffffull) {
            uint64_t cmd;

            if (k >= 0x100)
                return 0; /* more than the ring holds: the walk would never end */
            memcpy(&cmd, ring + (ts & 0xff) * AGX_KSM_ENTRY_BYTES + 0x10, 8);
            if ((cmd & ~1ull) == 0)
                return 0; /* F:0xf9b8: ldr w9, [x8] with x8 = 0 */
            fw_walked++;
        }
    }
    return 1;
}

static volatile uint32_t *rec_w(const struct agx_gpu *gg, unsigned buf, uint32_t off)
{
    return (volatile uint32_t *)((uint8_t *)gg->ksm.b[buf].va + off);
}

static void chan_done(const agx_chan_record *h, volatile uint32_t *p)
{
    uint32_t end = p[(AGX_KSM_PG_H + 0x40) / 4];

    ((agx_chan_record *)h)->read = h->write;
    p[AGX_KSM_PG_H / 4] = end;
    p[(AGX_KSM_PG_H + 0x30) / 4] = end;
}

static void light_udelay(fake_os *fo)
{
    if (fw_udelay)
        fw_udelay(fo);
    if ((script == SCRIPT_RECOVER || script == SCRIPT_RENDER || script == SCRIPT_SUBMIT) && !rec_deaf) { /* the firmware answers the host's ack (state 2) with its reset (3), and stops itself again until recover_cycles recoveries ran */
        volatile uint32_t *st = (volatile uint32_t *)(agx_gpu_rec_blk(&g) + AGX_GPU_REC_ST);

        if (fw_stops && *st == 0 && g.dev.rtkit != NULL && g.dev.rtkit->trace == 1) {
            ((volatile uint32_t *)(agx_gpu_rec_blk(&g) + AGX_GPU_REC_CNT))[0] = 1 + (uint32_t)g.rec_n;
            *st = 1;
        } else if (*st == 2 && fw_walks && !fw_walk()) {
            fw_crashed = 1; /* the firmware data-aborted in its reset: state 2 stays, no answer */
        } else if (*st == 2 && !fw_crashed) {
            fw_pb_phase2();
            *st = 3;
            recoveries++;
            if (fw_udelay_rerun_hang)
                submit_hang = 1;
            if (rec_clears && script == SCRIPT_SUBMIT) {
                *(volatile uint32_t *)((uint8_t *)g.rnd.b[AGX_RB_PMS].va + AGX_RND_PM_S2 + 0x54) = 0;
                *(volatile uint32_t *)((uint8_t *)g.rnd.b[AGX_RB_PMS].va + AGX_RND_PM_S1 + 0x70) = 0;
                inject_s2_54 = inject_s1_70 = 0;
            }
        } else if (*st == 0 && recoveries > 0 && recoveries < recover_cycles) {
            *st = 1;
        }
    }
    if ((script == SCRIPT_RENDER || script == SCRIPT_SUBMIT) && ev6_during_job) { /* the event is counted in this delay, the stamps only in the next one: the service loop sees it before the job is done */
        ev6_during_job--;
        g.fwr.memreqs++;
        return;
    }
    if ((script == SCRIPT_RENDER || script == SCRIPT_SUBMIT) && fault_once) { /* a type-4 event is counted while the job runs */
        fault_once = 0;
        g.fwr.faults++;
    }
    switch (script) {
    case SCRIPT_DM:
        chan_done(g.chans.ring[AGX_CHAN_RING_DM(AGX_DM_CL, 0)].hdr, rec_w(&g, AGX_KSM_B_REC, 0));
        break;
    case SCRIPT_COMPUTE: /* the job's stamp appears (the out buffer stays untouched: every checked word is wrong) */
        *rec_w(&g, AGX_KSM_B_STAMP, 4 * AGX_KSM_Q0) = g.nop_v;
        break;
    case SCRIPT_RENDER_Q:
        chan_done(g.chans.ring[AGX_CHAN_RING_DM(AGX_DM_TA, 0)].hdr, (volatile uint32_t *)g.rnd.b[AGX_RB_CH_TA].va);
        chan_done(g.chans.ring[AGX_CHAN_RING_DM(AGX_DM_3D, 0)].hdr, (volatile uint32_t *)g.rnd.b[AGX_RB_CH_3D].va);
        break;
    case SCRIPT_SUBMIT: /* the queue registration if it was dropped, then the stamps of the job and the indicators the test asks for */
        if (!agx_gpu_render_chan_done(&g)) {
            chan_done(g.chans.ring[AGX_CHAN_RING_DM(AGX_DM_TA, 0)].hdr, (volatile uint32_t *)g.rnd.b[AGX_RB_CH_TA].va);
            chan_done(g.chans.ring[AGX_CHAN_RING_DM(AGX_DM_3D, 0)].hdr, (volatile uint32_t *)g.rnd.b[AGX_RB_CH_3D].va);
        }
        *(volatile uint32_t *)((uint8_t *)g.rnd.b[AGX_RB_PMS].va + AGX_RND_PM_S2 + 0x54) = inject_s2_54;
        *(volatile uint32_t *)((uint8_t *)g.rnd.b[AGX_RB_PMS].va + AGX_RND_PM_S1 + 0x70) = inject_s1_70;
        if (chain_slot_inject != 0 && g.rnd.chain.n > chain_slot_inject)
            *(volatile uint32_t *)((uint8_t *)g.rnd.chain.s[chain_slot_inject].b[2].va + AGX_RND_PM_S1 + 0x70) = 2;
        if (g.rnd.b[AGX_RB_PMS].va != NULL)
            fw_pb_count(submit_hang || fw_pb_paused);
        if (submit_hang && inject_mmu_st != 0 && inject_mmu_after-- == 0) {
            fake_os_set64(&f, GFX + AGX_GFX_OFF_MMU_FAULT_STAT, inject_mmu_st);
            fake_os_set64(&f, GFX + AGX_GFX_OFF_MMU_FAULT_ADDR, inject_mmu_aw);
        }
        if (submit_hang || fw_pb_paused) /* fw_pb_paused: the TA queue waits for a PB resume that never comes (agx-int-112: the next job HANGS, no stamps) */
            break;
        /* fall through */
    case SCRIPT_RENDER:
        *rec_w(&g, AGX_KSM_B_STAMP, 4 * (g.rnd.cfg.set[AGX_RK_Q_TA] ? g.rnd.cfg.v[AGX_RK_Q_TA] : agx_rnd_knob_default(AGX_RK_Q_TA))) = g.rnd.val_ta;
        *rec_w(&g, AGX_KSM_B_STAMP, 4 * (g.rnd.cfg.set[AGX_RK_Q_3D] ? g.rnd.cfg.v[AGX_RK_Q_3D] : agx_rnd_knob_default(AGX_RK_Q_3D))) = g.rnd.val_3d;
        break;
    default:
        break;
    }
}

static struct agx_gpu_light_cfg cfg(void)
{
    struct agx_gpu_light_cfg c = {0};

    c.gfx_base = GFX;
    c.gfx_len = AGX_GFX_WIN_LEN;
    c.asc_base = ASC;
    c.handoff_pa = HANDOFF_PA;
    c.handoff_size = 0x4000;
    c.shl2_pa = SHL2_PA;
    c.shl2_size = 0x4000;
    c.fwroot_pa = FWROOT_PA;
    c.winram_top = 1ULL << 47;
    c.logbuf = &logbuf; /* the glues pass the armed mirror (F1 of the review) */
    return c;
}

static void m5_state(void)
{
    fake_os_init(&f);
    f.os.log = log_capture;
    f.os.map_phys = page_map;
    f.low_pa = 2; /* coherent blocks get a PA the UAT accepts */
    f.on_read = ps_follows;
    memset(&g, 0, sizeof g);
    memset(&logbuf, 0, sizeof logbuf);
    memset(logpage, 0, sizeof logpage);
    agx_logbuf_init(&logbuf, logpage, LOGBUF_PA);
    loglen = 0;
    logtext[0] = 0;
    memset(shl2_page, 0, sizeof shl2_page);
    memset(handoff_page, 0, sizeof handoff_page);
    fake_fw_set_handoff(&handoff_page[1]); /* the firmware raises +0x08 once it runs */
    memset(ttbat_page, 0, sizeof ttbat_page);
    memset(fwroot_page, 0, sizeof fwroot_page);
    fake_os_set32(&f, GFX + AGX_PMGR_PS_OFF_GFX, 0x0f040300);
    fake_os_set32(&f, GFX + AGX_PMGR_PS_OFF_AFR, 0x0f040300);
    fake_os_set32(&f, GFX + AGX_PMGR_PS_OFF_GPX, 0x1f0003ff);
    fake_os_set32(&f, GFX + AGX_GFX_FENDER_DYN_GATE, 0x6);
    fake_os_set32(&f, GFX + AGX_GFX_CHIP_INFO_0, 0x0b031100);
    fake_os_set32(&f, GFX + 0xd08000, 1);
    fake_os_set32(&f, GFX + 0xd0802c, TTBA);
    fake_os_set64(&f, GFX + AGX_OFF_ASC_GFX_RVBAR, 0x0000010001028001ULL);
    fake_os_set64(&f, GFX + AGX_OFF_ASC_GFX1_REG1, 0x0000010001078001ULL);
    fake_os_set32(&f, GFX + 0xd4c004, 0x3);
}

static void ensure_boot(void)
{
    struct agx_gpu_light_cfg c = cfg();

    if (booted)
        return;
    booted = 1;
    m5_state();
    fake_fw_attach(&f0, &f, ASC);
    fake_fw_attach2(&f1, &f, ASC1);
    fw_udelay = f.on_udelay;
    f.on_udelay = light_udelay;
    boot_st = agx_gpu_light_start(&g, &f.os, &c);
}

/* ---- inputs ---- */

/* ---- the boot word decode ----
 * REF_* is the monitor's inline decode of the boot word as it was before it moved into agx_gpu_in_from_word (agx_fwboot_hw.c at 4df5c5a2, bit for bit, over raw ADT properties:
 * presence, byte length, value). adt_read() is the monitor's reader (the property sizes it checks), which stays in the monitor. */
struct raw_prop { _Bool present; uint32_t len, v; };
struct raw_adt {
    struct raw_prop count, nstates, base, clks, ms, idle[3];
    _Bool ps_present;
    uint32_t ps_len, ps[64]; /* {Hz, mV} pairs, bin 0 then bin 1 */
};

static void ref_decode(struct agx_gpu_in *in, uint64_t arg, const struct raw_adt *r)
{
    in->fw1_absent = (arg & 1) != 0;
    in->ksm_r6 = (arg & 2) != 0;
    in->fw1_boot = (arg & 4) != 0;
    in->fw1_pwrctl = (arg & 8) != 0;
    in->ksm_cs_user = (arg & 32) != 0;
    in->ksm_gen_valloc = (arg & 128) != 0;
    in->ksm_gen_layout = (arg & 64) != 0;
    if (arg & 256) {
        uint32_t n = r->count.present && r->count.len == 4 ? r->count.v : 0;

        if (r->ps_present && n && n <= 16 && r->ps_len >= 16 * n) {
            in->perf_n = n;
            for (uint32_t i = 0; i < n; i++) {
                in->perf_mhz[i] = r->ps[2 * i] / 1000000;
                in->perf_mhz1[i] = r->ps[2 * n + 2 * i] / 1000000;
            }
        }
    }
    if (arg & 512) {
        if (r->nstates.present && r->base.present && r->clks.present && r->nstates.len == 4 && r->base.len == 4 && r->clks.len == 4) {
            in->pwr_fill = 1;
            in->pwr_max_state = r->nstates.v;
            in->pwr_base_pstate = r->base.v;
            in->pwr_aic_clks = r->clks.v;
        }
        if (in->pwr_fill && (arg & 1024)) {
            if (r->ms.present && r->ms.len == 4) {
                in->pwr_fill2 = 1;
                in->pwr_sample_ms = r->ms.v;
            }
        }
        in->dvfs_caps = in->pwr_fill && (arg & 2048) != 0;
        in->dvfs_nolimit = in->pwr_fill && (arg & 0x100000) != 0;
        in->dvfs_fixcaps = in->pwr_fill && (arg & 0x800000) != 0;
        in->dvfs_lim1_off = in->dvfs_caps && (arg & 0x400000) != 0;
        in->dvfs_floor = in->pwr_fill ? (uint32_t)((arg >> 24) & 15) : 0;
        in->dvfs_perf_pct = in->pwr_fill && in->perf_n != 0 && (arg & 0x10000000) != 0;
        in->dvfs_util = in->pwr_fill && (arg & 0x20000000) != 0;
    }
    if (arg & 0x200000) {
        const uint32_t dflt[3] = {AGX_DVFS_IDLE_OFF_MS_DEF, AGX_DVFS_FENDER_OFF_MS_DEF, AGX_DVFS_EARLY_WAKE_MS_DEF};
        uint32_t v[3];

        for (unsigned i = 0; i < 3; i++)
            v[i] = r->idle[i].present && r->idle[i].len == 4 && r->idle[i].v <= 1000 ? r->idle[i].v : dflt[i];
        in->pwr_idle_off = 1;
        in->idle_off_ms = v[0];
        in->fender_off_ms = v[1];
        in->early_wake_ms = v[2];
    }
    in->blk0_300 = (arg & 0x80000000ull) ? 4 : 0;
    in->hw_on_state = (arg & 0x40000000) ? 1 : 0;
    in->dvfs_fixed = (arg & 0x80000) != 0;
    in->hw_afr = (arg & 0xf000) ? (uint32_t)((arg >> 12) & 15) : (arg & 16) != 0 ? 1 : 0;
    in->core_cfg = ((arg & 0x10000) ? AGX_FWINIT_CORECFG_COUNT : 0) | ((arg & 0x20000) ? AGX_FWINIT_CORECFG_MASK : 0) | ((arg & 0x40000) ? AGX_FWINIT_CORECFG_CRE : 0);
}

static void adt_read(struct agx_gpu_adt_power *ap, const struct raw_adt *r)
{
    uint32_t n = r->count.present && r->count.len == 4 ? r->count.v : 0;

    memset(ap, 0, sizeof *ap);
    if (r->ps_present && n && n <= 16 && r->ps_len >= 16 * n) {
        ap->perf_valid = 1;
        ap->perf_n = n;
        for (uint32_t i = 0; i < n; i++) {
            ap->perf_mhz[i] = r->ps[2 * i] / 1000000;
            ap->perf_mhz1[i] = r->ps[2 * n + 2 * i] / 1000000;
        }
    }
    if (r->nstates.present && r->nstates.len == 4) { ap->num_states_valid = 1; ap->num_states = r->nstates.v; }
    if (r->base.present && r->base.len == 4) { ap->base_pstate_valid = 1; ap->base_pstate = r->base.v; }
    if (r->clks.present && r->clks.len == 4) { ap->aic_clks_valid = 1; ap->aic_clks = r->clks.v; }
    if (r->ms.present && r->ms.len == 4) { ap->sample_ms_valid = 1; ap->sample_ms = r->ms.v; }
    for (unsigned i = 0; i < 3; i++)
        if (r->idle[i].present && r->idle[i].len == 4) { ap->idle_valid[i] = 1; ap->idle_ms[i] = r->idle[i].v; }
}

static struct raw_adt full_adt(void)
{
    struct raw_adt r;

    memset(&r, 0, sizeof r);
    r.count = (struct raw_prop){1, 4, 4};
    r.ps_present = 1;
    r.ps_len = 16 * 4;
    for (uint32_t i = 0; i < 4; i++) {
        r.ps[2 * i] = (338 + 100 * i) * 1000000u;      /* bin 0 */
        r.ps[2 * i + 1] = 700 + i;
        r.ps[8 + 2 * i] = (320 + 90 * i) * 1000000u;   /* bin 1 */
        r.ps[8 + 2 * i + 1] = 650 + i;
    }
    r.nstates = (struct raw_prop){1, 4, 13};
    r.base = (struct raw_prop){1, 4, 1};
    r.clks = (struct raw_prop){1, 4, 0x30d40};
    r.ms = (struct raw_prop){1, 4, 8};
    r.idle[0] = (struct raw_prop){1, 4, 7};
    r.idle[1] = (struct raw_prop){1, 4, 5000}; /* above 1000: the default */
    r.idle[2] = (struct raw_prop){1, 4, 9};
    return r;
}

static void check_word(uint64_t w, const struct raw_adt *r, const char *what)
{
    struct agx_gpu_in a, b;
    struct agx_gpu_adt_power ap;

    memset(&a, 0, sizeof a);
    memset(&b, 0, sizeof b);
    ref_decode(&a, w, r);
    adt_read(&ap, r);
    agx_gpu_in_from_word(&b, w, &ap);
    if (memcmp(&a, &b, sizeof a) != 0)
        fprintf(stderr, "decode differs: word %llu, %s\n", (unsigned long long)w, what);
    CHECK(memcmp(&a, &b, sizeof a) == 0);
}

TEST(word_decode_is_bit_identical_to_the_monitors_old_inline_decode) {
    static const uint64_t words[] = {0, 1, 2, 3, 14, 78, 206, 1614, 1742, 5246542, 13635150, 818941774, 821038926, 0x200000 | 78, 0x200000 | 1614, 0xffffffffull, 0xf0000000ull | 0x300e4e,
                                     (5ull << 24) | 1614, 65614, 131150, 196686, 262222, 30 | (3u << 12), 0x80000000ull | 1614, 0x40000000 | 1614, 0x80000 | 1614, 0x10000000 | 1614, 0x10000000 | 256 | 512 | 1};
    struct raw_adt r = full_adt();
    struct raw_prop *props[] = {&r.count, &r.nstates, &r.base, &r.clks, &r.ms, &r.idle[0], &r.idle[1], &r.idle[2]};
    unsigned n = 0;

    for (unsigned i = 0; i < sizeof words / sizeof words[0]; i++) {
        struct raw_adt x = full_adt();

        check_word(words[i], &x, "all present");
        for (unsigned p = 0; p < 8; p++) {
            struct raw_adt y = full_adt();
            struct raw_prop *q = (struct raw_prop *)((char *)&y + ((char *)props[p] - (char *)&r));

            q->present = 0;
            check_word(words[i], &y, "one property missing");
            y = full_adt();
            q = (struct raw_prop *)((char *)&y + ((char *)props[p] - (char *)&r));
            q->len = 8;
            check_word(words[i], &y, "one property of the wrong size");
            n += 2;
        }
        x.ps_present = 0;
        check_word(words[i], &x, "perf-states missing");
        x = full_adt();
        x.ps_len = 16 * 4 - 4;
        check_word(words[i], &x, "perf-states too short");
        x = full_adt();
        x.count.v = 17;
        check_word(words[i], &x, "count above 16");
        x = full_adt();
        x.count.v = 0;
        check_word(words[i], &x, "count 0");
        memset(&x, 0, sizeof x);
        check_word(words[i], &x, "no ADT at all");
        n += 5;
    }
    CHECK(n > 500);
    /* a few spot values, so that the comparison cannot pass on two empty structs */
    {
        struct agx_gpu_in in;
        struct agx_gpu_adt_power ap;

        adt_read(&ap, &r);
        memset(&in, 0, sizeof in);
        agx_gpu_in_from_word(&in, 1614, &ap);
        CHECK(in.pwr_fill && in.pwr_fill2 && !in.dvfs_caps && in.perf_n == 0 && in.pwr_sample_ms == 8 && in.pwr_max_state == 13);
        memset(&in, 0, sizeof in);
        agx_gpu_in_from_word(&in, 818941774, &ap);
        CHECK(in.dvfs_caps && in.dvfs_nolimit && in.dvfs_fixcaps && in.dvfs_lim1_off && in.dvfs_perf_pct && in.dvfs_util && in.perf_n == 4 && in.perf_mhz[1] == 438 && in.perf_mhz1[1] == 410);
        memset(&in, 0, sizeof in);
        agx_gpu_in_from_word(&in, 0x200000, &ap);
        CHECK(in.pwr_idle_off && in.idle_off_ms == 7 && in.fender_off_ms == AGX_DVFS_FENDER_OFF_MS_DEF && in.early_wake_ms == 9);
        memset(&in, 0, sizeof in);
        agx_gpu_in_from_word(&in, 818941774, NULL);
        CHECK(!in.pwr_fill && !in.dvfs_caps && !in.dvfs_perf_pct && in.perf_n == 0 && in.ksm_r6 && in.fw1_boot && in.fw1_pwrctl && in.ksm_gen_layout);
    }
}

/* the driver start: the monitor's decode of word 818941774 (ADT valid) plus the documented non-word fields */
static struct agx_gpu_light_cfg cfg_adt(void)
{
    struct agx_gpu_light_cfg c = cfg();
    struct raw_adt r = full_adt();

    adt_read(&c.adt, &r);
    return c;
}

TEST(light_inputs_with_valid_adt_equal_the_monitors_decode_of_word_818941774) {
    struct agx_gpu_light_cfg c = cfg_adt();
    struct agx_gpu_in in, ref;
    struct raw_adt r = full_adt();

    CHECK_EQ((uint64_t)AGX_GPU_START_WORD, 818941774ull);
    CHECK(agx_gpu_light_adt_complete(&c.adt));
    agx_gpu_light_inputs(&in, &c);
    memset(&ref, 0, sizeof ref);
    ref_decode(&ref, 818941774, &r);
    /* the non-word fields of the monitor's inputs(): bases and regions from the ADT / constants, regwin, rtkit_buf_flags, shl2_write_ok, pio_regions, init_magic */
    ref.gfx_base = c.gfx_base; ref.gfx_len = c.gfx_len; ref.asc_base = c.asc_base;
    ref.handoff_pa = c.handoff_pa; ref.handoff_size = c.handoff_size;
    ref.shl2_pa = c.shl2_pa; ref.shl2_size = c.shl2_size; ref.fwroot_pa = c.fwroot_pa;
    ref.regwin_fwva = AGX_MM_REGWIN_BASE; ref.rtkit_buf_flags = 3; ref.shl2_write_ok = 1; ref.pio_regions = 1; ref.init_magic = AGX_INIT_MAGIC_3514_60;
    CHECK(memcmp(&in, &ref, sizeof in) == 0);
    CHECK(in.ksm_r6 && in.fw1_boot && in.fw1_pwrctl && in.ksm_gen_layout && in.pwr_fill && in.pwr_fill2);          /* 2, 4, 8, 64, 512, 1024 */
    CHECK(in.perf_n == 4 && in.dvfs_caps && in.dvfs_nolimit && in.dvfs_lim1_off && in.dvfs_fixcaps && in.dvfs_perf_pct && in.dvfs_util); /* 256, 2048, 0x100000, 0x400000, 0x800000, 0x10000000, 0x20000000 */
    CHECK(!in.ksm_gen_valloc && !in.pwr_idle_off && !in.fw1_absent && in.dvfs_floor == 0 && in.hw_afr == 0 && in.core_cfg == 0 && !in.dvfs_fixed && in.blk0_300 == 0 && in.hw_on_state == 0);
    CHECK(in.shl2_write_ok && in.pio_regions && in.rtkit_buf_flags == 3 && in.regwin_fwva == AGX_MM_REGWIN_BASE && in.init_magic == AGX_INIT_MAGIC_3514_60);
    CHECK_EQ(in.gfx_base, GFX);
    CHECK_EQ(in.handoff_pa, HANDOFF_PA);
    CHECK_EQ(in.pwr_max_state, 13);
    CHECK_EQ(in.pwr_sample_ms, 8);
    c.ksm_gen_valloc = 1; /* the glue's choice only: nothing else moves */
    agx_gpu_light_inputs(&in, &c);
    ref.ksm_gen_valloc = 1;
    CHECK(memcmp(&in, &ref, sizeof in) == 0);
}

TEST(light_inputs_with_the_m5pro_constant_adt_turn_every_word_bit_on) {
    struct agx_gpu_light_cfg c = cfg();
    struct agx_gpu_in in;

    agx_gpu_light_adt_m5pro(&c.adt);
    CHECK(agx_gpu_light_adt_complete(&c.adt));
    agx_gpu_light_inputs(&in, &c);
    CHECK(in.pwr_fill && in.pwr_fill2 && in.dvfs_caps && in.dvfs_nolimit && in.dvfs_lim1_off && in.dvfs_fixcaps && in.dvfs_perf_pct && in.dvfs_util);
    CHECK_EQ(in.perf_n, 14);
    CHECK_EQ(in.perf_mhz[1], 338);
    CHECK_EQ(in.perf_mhz[13], 1620);
    CHECK_EQ(in.pwr_max_state, 13);
    CHECK_EQ(in.pwr_base_pstate, 1);
    CHECK_EQ(in.pwr_aic_clks, 0x30d40);
    CHECK_EQ(in.pwr_sample_ms, 8);
}

TEST(light_inputs_perf_floor_sets_the_init_floor_only_with_the_fill) {
    struct agx_gpu_light_cfg c = cfg();
    struct agx_gpu_in in;

    agx_gpu_light_adt_m5pro(&c.adt);
    agx_gpu_light_inputs(&in, &c);
    CHECK_EQ(in.dvfs_floor, 0u); /* default: none */
    c.perf_floor = 10;
    agx_gpu_light_inputs(&in, &c);
    CHECK_EQ(in.dvfs_floor, 10u);
    c.adt = (struct agx_gpu_adt_power){0}; /* no fill: no floor */
    agx_gpu_light_inputs(&in, &c);
    CHECK_EQ(in.dvfs_floor, 0u);
}

TEST(light_inputs_without_valid_adt_keep_the_fill_and_the_controller_bits_off) {
    struct agx_gpu_light_cfg c = cfg();
    struct agx_gpu_in in;

    CHECK(!agx_gpu_light_adt_complete(&c.adt));
    agx_gpu_light_inputs(&in, &c);
    CHECK(in.ksm_r6 && in.fw1_boot && in.fw1_pwrctl && in.ksm_gen_layout);       /* bits 2, 4, 8, 64 need no ADT */
    CHECK(!in.pwr_fill && !in.pwr_fill2);                                         /* AGX UNRESOLVED(adt-power-tables): off, not guessed */
    CHECK(!in.dvfs_caps && !in.dvfs_nolimit && !in.dvfs_fixcaps && !in.dvfs_lim1_off && !in.dvfs_perf_pct && !in.dvfs_util && in.perf_n == 0);
    CHECK(in.shl2_write_ok && in.pio_regions && in.rtkit_buf_flags == 3 && in.regwin_fwva == AGX_MM_REGWIN_BASE && in.init_magic == AGX_INIT_MAGIC_3514_60);
    CHECK(!in.ksm_gen_valloc && !in.pwr_idle_off);
    CHECK_EQ(in.gfx_base, GFX);
    CHECK_EQ(in.handoff_pa, HANDOFF_PA);
    /* a partly valid set is as good as none: no half-configured controller (caps without MHz tables, a fill without the sample period ...) */
    for (unsigned p = 0; p < 6; p++) {
        struct agx_gpu_light_cfg d = cfg_adt();

        switch (p) {
        case 0: d.adt.perf_valid = 0; break;
        case 1: d.adt.num_states_valid = 0; break;
        case 2: d.adt.base_pstate_valid = 0; break;
        case 3: d.adt.aic_clks_valid = 0; break;
        case 4: d.adt.sample_ms_valid = 0; break;
        default: d.adt.perf_n = 0; break;
        }
        CHECK(!agx_gpu_light_adt_complete(&d.adt));
        agx_gpu_light_inputs(&in, &d);
        CHECK(!in.pwr_fill && !in.pwr_fill2 && !in.dvfs_caps && !in.dvfs_perf_pct && !in.dvfs_util && in.perf_n == 0);
    }
}

TEST(light_start_logs_one_line_when_the_adt_values_are_not_valid_and_none_when_they_are) {
    struct agx_gpu_light_cfg c = cfg();
    struct agx_gpu gg;
    fake_os fo;
    size_t at;
    const char *p, *q;

    c.read_only = 1;
    c.winram_top = 0;
    fake_os_init(&fo);
    fo.os.log = log_capture;
    fake_os_set32(&fo, GFX + AGX_PMGR_PS_OFF_GFX, 0x0f040300);
    fake_os_set32(&fo, GFX + AGX_GFX_CHIP_INFO_0, 0x0b031100);
    memset(&gg, 0, sizeof gg);
    at = loglen;
    (void)agx_gpu_light_start(&gg, &fo.os, &c);
    p = strstr(logtext + at, "AGX UNRESOLVED(adt-power-tables)");
    CHECK(p != NULL);
    CHECK(p != NULL && strstr(p, "818941774") != NULL && strstr(p, "not cleared for render on hardware") != NULL);
    q = p != NULL ? strstr(p + 1, "AGX UNRESOLVED(adt-power-tables)") : NULL;
    CHECK(q == NULL); /* one line */
    c = cfg_adt();
    c.read_only = 1;
    c.winram_top = 0;
    memset(&gg, 0, sizeof gg);
    at = loglen;
    (void)agx_gpu_light_start(&gg, &fo.os, &c);
    CHECK(strstr(logtext + at, "adt-power-tables") == NULL);
}

TEST(light_start_refuses_without_the_windows_ram_bound_before_any_write) {
    struct agx_gpu_light_cfg c = cfg();
    struct agx_gpu gg;
    fake_os fo;
    size_t n;

    c.winram_top = 0;
    fake_os_init(&fo);
    memset(&gg, 0, sizeof gg);
    CHECK_EQ(agx_gpu_light_start(&gg, &fo.os, &c), AGX_EINVAL);
    (void)fake_os_writes(&fo, &n);
    CHECK_EQ(n, 0);
}

TEST(light_start_read_only_stops_after_the_probe_writes_nothing_and_needs_no_ram_bound) {
    struct agx_gpu_light_cfg c = cfg();
    struct agx_gpu gg;
    fake_os fo;
    size_t n;

    c.read_only = 1;
    c.winram_top = 0; /* the unarmed WDDM start runs without it */
    fake_os_init(&fo);
    fake_os_set32(&fo, GFX + AGX_PMGR_PS_OFF_GFX, 0x0f040300);
    fake_os_set32(&fo, GFX + AGX_GFX_CHIP_INFO_0, 0x0b031100);
    memset(&gg, 0, sizeof gg);
    CHECK_EQ(agx_gpu_light_start(&gg, &fo.os, &c), AGX_EPOLICY);
    CHECK(!gg.ready);
    CHECK(!gg.bu.armed);
    CHECK_EQ(gg.bu.reached, AGX_BS_PROBE);
    (void)fake_os_writes(&fo, &n);
    CHECK_EQ(n, 0);
}

/* ---- start, both roles ---- */

TEST(light_start_boots_both_roles_and_binds_both_ring_sets) {
    ensure_boot();
    CHECK_EQ(boot_st, AGX_OK);
    CHECK(g.ready);
    CHECK(g.rtkit.gfx_ready);
    CHECK(g.fw1.rtkit.gfx_ready);               /* role 1: the old WDDM glue booted role 0 only */
    CHECK_EQ(f0.acks, 1);
    CHECK_EQ(f1.acks, 1);
    CHECK(f0.ack_seq > f1.ready_pop_seq);       /* 0x89 to role 0 only after role 1's ready word, then to role 1 */
    CHECK(f1.ack_seq > f0.ack_seq);
    CHECK_EQ(f0.protocol_errors + f1.protocol_errors, 0);
    CHECK(g.fwr.bound && g.fwr1.bound);
    CHECK(g.ksm_on && g.rings);
    CHECK(g.fw.params.fw1_present && g.dev.asc_outbox_late);
    CHECK(g.ksm.gpu_r6 && g.ksm.gen_layout);
}

/* F1: the mirror PA reaches the handoff region (the only way the EL2 monitor's `hwprobe agxlog` finds the Windows-side lines). The armed ladder, which starts the
 * firmware, publishes in the tail slot AGX_HANDOFF_OFF_LOGBUF_LIVE (the +0x10 slot belongs to the init-probe ladder); an unarmed mirror publishes nothing */
TEST(light_start_publishes_the_log_mirror_pa_in_the_handoff_tail_slot) {
    ensure_boot();
    CHECK_EQ(boot_st, AGX_OK);
    CHECK_EQ(g.bu.logbuf, &logbuf);
    CHECK_EQ(handoff_page[AGX_HANDOFF_OFF_LOGBUF_LIVE / 8], LOGBUF_PA);
}

TEST(light_start_without_a_mirror_sets_no_bringup_logbuf) {
    struct agx_gpu_light_cfg c = cfg();
    struct agx_gpu gg;
    fake_os fo;

    c.logbuf = NULL;
    c.read_only = 1;
    fake_os_init(&fo);
    memset(&gg, 0, sizeof gg);
    (void)agx_gpu_light_start(&gg, &fo.os, &c);
    CHECK(gg.bu.logbuf == NULL);
}

/* F4: the VA allocator of the generated layout is an input of the start (agxsys 1, WDDM 0) and reaches the KSM block */
TEST(light_ksm_va_allocator_is_a_cfg_input_default_off) {
    struct agx_gpu_light_cfg c = cfg();
    struct agx_gpu_in in;

    CHECK(!c.ksm_gen_valloc);
    agx_gpu_light_inputs(&in, &c);
    CHECK(!in.ksm_gen_valloc && in.ksm_gen_layout);
    c.ksm_gen_valloc = 1;
    agx_gpu_light_inputs(&in, &c);
    CHECK(in.ksm_gen_valloc && in.ksm_gen_layout); /* the start word with bit 128 on top */
    CHECK(!g.ksm.gen_valloc); /* the shared boot of this file ran with the default */
}

TEST(light_start_is_one_attempt_per_boot) {
    struct agx_gpu_light_cfg c = cfg();
    size_t n0, n1;

    ensure_boot();
    (void)fake_os_writes(&f, &n0);
    CHECK_EQ(agx_gpu_light_start(&g, &f.os, &c), AGX_EPOLICY);
    (void)fake_os_writes(&f, &n1);
    CHECK_EQ(n0, n1);
    CHECK(strstr(logtext, "one attempt per boot") != NULL);
}

/* ---- queue setup and the compute job ---- */

TEST(light_queue_setup_times_out_without_the_firmware_and_completes_when_it_takes_the_record) {
    ensure_boot();
    CHECK_EQ(boot_st, AGX_OK);
    script = SCRIPT_NONE;
    CHECK_EQ(agx_gpu_light_queue_setup(&g, 3), AGX_ETIMEDOUT);
    CHECK(!g.dm_done);
    g.ksm.ts = 1; /* a fresh queue-setup record for the retry: the first send stays pending in the ring, the model consumes it below */
    script = SCRIPT_DM;
    CHECK_EQ(agx_gpu_light_queue_setup(&g, 20), AGX_OK);
    CHECK(g.dm_done);
    script = SCRIPT_NONE;
}

TEST(light_compute_refuses_an_unbuilt_kernel_as_unresolved_and_checks_every_word_of_a_completed_job) {
    struct agx_gpu_light_job r;

    ensure_boot();
    CHECK(g.dm_done);
    CHECK_EQ(agx_gpu_light_compute(&g, 0xfffff, 5, &r), AGX_EUNRESOLVED);
    CHECK(strstr(logtext, "AGX UNRESOLVED(ktab-window)") != NULL);
    script = SCRIPT_COMPUTE;
    CHECK_EQ(agx_gpu_light_compute(&g, 3, 20, &r), AGX_EIO); /* completes (the stamp is there) with the out buffer untouched: 64 of 64 words wrong */
    CHECK_EQ(r.outcome, AGX_GPU_JOB_DONE);
    CHECK_EQ(r.bad, 64);
    CHECK(g.ksm.hw);                 /* the KSM hardware configuration was written once */
    CHECK_EQ(g.nops, 1);
    script = SCRIPT_NONE;
}

TEST(light_compute_without_a_stamp_is_a_timeout_and_a_hang_the_recovery_could_not_ack) {
    struct agx_gpu_light_job r;

    ensure_boot();
    script = SCRIPT_NONE;
    CHECK_EQ(agx_gpu_light_compute(&g, 3, 3, &r), AGX_ETIMEDOUT);
    CHECK(r.outcome == AGX_GPU_JOB_HUNG); /* the handshake state is not 0 / the firmware does not stop: refused */
}

TEST(light_compute_hang_is_recovered_and_the_job_sent_once_more) {
    struct agx_gpu_light_job r;
    volatile uint32_t *st = (volatile uint32_t *)(agx_gpu_rec_blk(&g) + AGX_GPU_REC_ST);

    ensure_boot();
    *st = 1; /* the firmware stopped itself, count 1: the core goes straight to the ack */
    ((volatile uint32_t *)(agx_gpu_rec_blk(&g) + AGX_GPU_REC_CNT))[0] = 1 + (uint32_t)g.rec_n;
    recoveries = 0;
    recover_cycles = 2; /* the resend hangs too: the firmware stops itself once more */
    script = SCRIPT_RECOVER;
    CHECK_EQ(agx_gpu_light_compute(&g, 3, 3, &r), AGX_ETIMEDOUT); /* recovered, resent, no stamp again: REAL HANG */
    CHECK_EQ(recoveries, 2);
    CHECK(r.outcome == AGX_GPU_JOB_HUNG_REAL);
    CHECK_EQ(g.nops, 4); /* the earlier tests sent two jobs; this one sent its job twice (stamps 3 and 4) */
    script = SCRIPT_NONE;
    CHECK_EQ(*st, 0);
}

/* ---- the render job ---- */

static uint8_t rpl_img[0x4000];
static void rpl_w32(uint8_t *b, size_t o, uint32_t v) { memcpy(b + o, &v, 4); }
static void rpl_w64(uint8_t *b, size_t o, uint64_t v) { memcpy(b + o, &v, 8); }

/* the synthetic container of tests/agx_el2_host (three segments, three relocation sites) */
static size_t rpl_synth(void)
{
    const uint32_t nseg = 3, nrel = 3, seg_off = 0x40, rel_off = seg_off + nseg * 32, rec_off = rel_off + nrel * 24, d0 = 0x1000, d1 = 0x2000, total = 0x3000;
    uint8_t *fp = rpl_img, *p;

    memset(rpl_img, 0, sizeof rpl_img);
    memcpy(fp, "AGXRPL01", 8);
    rpl_w32(fp, 8, 1); rpl_w32(fp, 0x10, nseg); rpl_w32(fp, 0x14, nrel); rpl_w32(fp, 0x18, rec_off); rpl_w32(fp, 0x1c, 0x9d0); rpl_w32(fp, 0x20, seg_off); rpl_w32(fp, 0x24, rel_off); rpl_w32(fp, 0x28, total);
    p = fp + seg_off;
    rpl_w64(p, 0, 0x18000); rpl_w32(p, 8, 0x4000); rpl_w32(p, 12, d0); rpl_w32(p, 16, 0x1000); rpl_w32(p, 28, 36);
    p += 32; rpl_w64(p, 0, 0x10000118000ull); rpl_w32(p, 8, 0x4000); rpl_w32(p, 12, d1); rpl_w32(p, 16, 0x1000); rpl_w32(p, 28, 40);
    p += 32; rpl_w64(p, 0, 0x10000080000ull); rpl_w32(p, 8, 0x8000); rpl_w32(p, 24, 2); rpl_w32(p, 28, 27);
    p = fp + rel_off;
    rpl_w32(p, 0, 1); rpl_w32(p, 4, 0x20); rpl_w32(p, 8, 0); rpl_w64(p, 16, 0x10000118168ull);
    p += 24; rpl_w32(p, 0, 0xffffffffu); rpl_w32(p, 4, 0); rpl_w32(p, 8, 0); rpl_w64(p, 16, 0x18000);
    p += 24; rpl_w32(p, 0, 0xffffffffu); rpl_w32(p, 4, 0x398); rpl_w32(p, 8, 0); rpl_w64(p, 16, 0x10000118400ull);
    rpl_w64(fp, rec_off + 0, 0x18000);
    rpl_w64(fp, rec_off + 0x398, 0x10000118400ull);
    /* the other address words every captured scene has non-zero (agx_user_seen.h: zero is refused there), all inside the staged segments */
    rpl_w64(fp, rec_off + 0x060, 0x18200); rpl_w64(fp, rec_off + 0x068, 0x18240); rpl_w64(fp, rec_off + 0x228, 0x18280); rpl_w64(fp, rec_off + 0x3a8, 0x10000118440ull);
    rpl_w64(fp, rec_off + 0x3b0, 0x18300); rpl_w64(fp, rec_off + 0x3b8, 0x18340); rpl_w64(fp, rec_off + 0x4a8, 0x10000118480ull); rpl_w64(fp, rec_off + 0x710, 0x100001184c0ull);
    rpl_w64(fp, rec_off + 0x720, 0x10000118500ull);
    ub_fill_seen_ref(fp + rec_off); /* every word that is neither an address nor must-be-zero: the values of one captured scene (64 x 64 render size, one layer, one sample) */
    rpl_w64(fp, rec_off + 0x0, 0x18000);
    rpl_w64(fp, d1 + 0x20, 0x10000118168ull);
    return total;
}

TEST(light_render_without_replay_bytes_is_unresolved_and_allocates_nothing) {
    struct agx_gpu_light_render r;
    size_t n0, n1;

    ensure_boot();
    (void)fake_os_writes(&f, &n0);
    CHECK_EQ(agx_gpu_light_render(&g, NULL, 0, NULL, 0, 1, 5, &r), AGX_EUNRESOLVED);
    CHECK(strstr(logtext, "AGX UNRESOLVED(replay-source)") != NULL);
    CHECK(!g.rnd.allocated);
    (void)fake_os_writes(&f, &n1);
    CHECK_EQ(n0, n1);
}

TEST(light_render_runs_the_replay_set_through_alloc_queues_stage_and_both_kicks) {
    struct agx_gpu_light_render r;
    struct agx_gpu_light_knob k = {AGX_RK_RT_SENTINEL, 0};
    size_t n = rpl_synth();

    ensure_boot();
    CHECK(g.dm_done);
    script = SCRIPT_RENDER_Q;
    /* both stamps do not arrive: the run times out, the queues and the stage are in place */
    CHECK_EQ(agx_gpu_light_render(&g, rpl_img, n, &k, 1, 1, 3, &r), AGX_ETIMEDOUT);
    CHECK(!r.done);
    CHECK(g.rnd.allocated && g.rnd.queues && g.rnd.rpl.on);
    CHECK(g.rnd.cfg.set[AGX_RK_RT_SENTINEL] && g.rnd.cfg.v[AGX_RK_RT_SENTINEL] == 0);
    CHECK_EQ(g.rnd.ts[0], 2);               /* TA and 3D both kicked: TS 1 consumed */
    CHECK_EQ(g.rnd.ts[1], 2);
    CHECK_EQ(g.rnd.val_ta, 0x5a5a1002u);    /* stamp base 0x5a5a1000 + 2n */
    CHECK(!g.rnd.cfg.set[AGX_RK_SKIP_TA] && !g.rnd.cfg.set[AGX_RK_SKIP_3D]); /* the stage-C override is undone */
    /* the second job of the boot: the stamps arrive */
    script = SCRIPT_RENDER;
    CHECK_EQ(agx_gpu_light_render(&g, rpl_img, n, NULL, 0, 2, 20, &r), AGX_OK);
    CHECK(r.done);
    CHECK_EQ(g.rnd.val_ta, 0x5a5a1004u);
    script = SCRIPT_NONE;
}

/* PERF.md item 1 (RtmZeroNeed): with the switch on a render job zeroes only the RTM part its layout (and the earlier jobs since the last zeroing) used; off = the whole buffer */
TEST(light_render_rtm_zero_need_zeroes_the_layout_part_only_and_off_zeroes_all) {
    struct agx_gpu_light_render r;
    size_t n = rpl_synth();
    uint8_t *rtm;
    uint64_t bytes, need, i, bad = 0;

    ensure_boot();
    script = SCRIPT_RENDER;
    g.dev.rtm_zero_need = 1;
    CHECK_EQ(agx_gpu_light_render(&g, rpl_img, n, NULL, 0, 2, 20, &r), AGX_OK); /* the first job with the switch: the history is unknown, the whole buffer */
    rtm = (uint8_t *)g.rnd.b[AGX_RB_RTM].va;
    bytes = g.rnd.b[AGX_RB_RTM].bytes;
    need = g.rnd.rtm_lay.need;
    CHECK(rtm != NULL && need != 0 && need < bytes);
    CHECK(g.rnd.rtm_hw_va == rtm && g.rnd.rtm_hw == need);
    memset(rtm, 0xab, (size_t)bytes);
    CHECK_EQ(agx_gpu_light_render(&g, rpl_img, n, NULL, 0, 2, 20, &r), AGX_OK);
    for (i = 0; i < need; i++)
        bad += rtm[i] != 0;
    CHECK_EQ(bad, 0u);
    CHECK_EQ(rtm[need], 0xab);           /* past the span: not touched */
    CHECK_EQ(rtm[bytes - 1], 0xab);
    g.dev.rtm_zero_need = 0;
    CHECK_EQ(agx_gpu_light_render(&g, rpl_img, n, NULL, 0, 2, 20, &r), AGX_OK);
    for (i = 0, bad = 0; i < bytes; i++)
        bad += rtm[i] != 0;
    CHECK_EQ(bad, 0u);
    CHECK(g.rnd.rtm_hw_va == NULL);
    script = SCRIPT_NONE;
}

/* F7: the light path answers only the type-6 events of its own job: the events counted before the job (earlier jobs, or boot) are not re-answered with a devctl-8 grant reply.
 * The reply is pushed only with the GROW knob set (the monitor's default is "not answered"), so the test sets GROW 1 and counts the devctl ring's write pointer. */
TEST(light_render_answers_only_the_type_6_events_of_its_own_job) {
    struct agx_gpu_light_render r;
    struct agx_gpu_light_knob k = {AGX_RK_GROW, 1};
    struct agx_chan_ring *dc;
    size_t n = rpl_synth();
    uint32_t w0;

    ensure_boot();
    dc = &g.chans.ring[AGX_CHAN_RING_DEVCTL(0)];
    CHECK(g.rnd.queues);
    /* two events were counted by earlier work: a third job must not answer them */
    g.fwr.memreqs += 2;
    script = SCRIPT_RENDER;
    w0 = dc->hdr->write;
    CHECK_EQ(agx_gpu_light_render(&g, rpl_img, n, &k, 1, 3, 20, &r), AGX_OK);
    CHECK_EQ(dc->hdr->write, w0);
    /* one event during the next job is answered exactly once */
    ev6_during_job = 1;
    w0 = dc->hdr->write;
    CHECK_EQ(agx_gpu_light_render(&g, rpl_img, n, &k, 1, 4, 20, &r), AGX_OK);
    CHECK_EQ(dc->hdr->write, w0 + 1);
    script = SCRIPT_NONE;
}

/* the firmware parks itself (REC_ST 1) in the step that counts the type-4, i.e. DURING the job (KMDLATCH K2 latches a firmware that is parked already at the entry of a job) */
static void st_with_fault_once(fake_os *fo)
{
    (void)fo;
    if (fault_once && g.rnd.allocated) {
        ((volatile uint32_t *)(agx_gpu_rec_blk(&g) + AGX_GPU_REC_CNT))[0] = 1 + (uint32_t)g.rec_n;
        *(volatile uint32_t *)(agx_gpu_rec_blk(&g) + AGX_GPU_REC_ST) = 1;
    }
}

TEST(light_render_type_4_after_the_job_acks_the_self_stop_through_the_recovery) {
    struct agx_gpu_light_render r;
    volatile uint32_t *st = (volatile uint32_t *)(agx_gpu_rec_blk(&g) + AGX_GPU_REC_ST);
    size_t n = rpl_synth();

    ensure_boot();
    CHECK(g.rnd.allocated);
    /* no type-4: the job completes, no recovery runs */
    script = SCRIPT_RENDER;
    recover_cycles = 1;
    recoveries = 0;
    CHECK_EQ(agx_gpu_light_render(&g, rpl_img, n, NULL, 0, 3, 20, &r), AGX_OK);
    CHECK_EQ(r.new_faults, 0);
    CHECK_EQ(r.rec_after, -1);
    /* a type-4 is counted while the job runs and the firmware stopped itself (state 1, #1121): the tail acks it, the render registration is dropped (level 2) */
    fault_once = 1;
    fw_udelay = st_with_fault_once;
    CHECK_EQ(agx_gpu_light_render(&g, rpl_img, n, NULL, 0, 4, 20, &r), AGX_OK);
    fw_udelay = NULL;
    CHECK_EQ(r.new_faults, 1);
    CHECK_EQ(r.rec_after, 0);
    CHECK_EQ(recoveries, 1);
    CHECK_EQ(*st, 0);
    CHECK(!g.rnd.queues); /* the firmware reset dropped the queue registration */
    script = SCRIPT_NONE;
}

/* ---- the DVFS guard in front of the light compute and render kicks, and the kernel table ---- */

static uint8_t pb_saved[0x12728], cfg_saved[0x1000];

static void put32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }

/* an UNSAFE controller state: quantum set and a cap word below 100 (the freeze class, hwq4-7c); unsafe_off puts the blocks back */
static void unsafe_on(void)
{
    uint8_t *pb = agx_gpu_dvfs_pb(&g), *c = agx_gpu_dvfs_cfg(&g);

    memcpy(pb_saved, pb, sizeof pb_saved);
    memcpy(cfg_saved, c, sizeof cfg_saved);
    put32(pb + AGX_DVFS_PB_QUANTUM, 0x186a);
    put32(pb + AGX_DVFS_PB_CUR, 1);
    put32(pb + AGX_DVFS_PB_TARGET, 1300);
    put32(pb + AGX_DVFS_PB_CAP_PPM, 99);
}

static void unsafe_off(void)
{
    memcpy(agx_gpu_dvfs_pb(&g), pb_saved, sizeof pb_saved);
    memcpy(agx_gpu_dvfs_cfg(&g), cfg_saved, sizeof cfg_saved);
}

static void log_reset(void)
{
    loglen = 0;
    logtext[0] = 0;
}

TEST(ktab_kernel_240_resolves_with_the_kernel_drivers_own_defines) {
    const struct agx_ktab_ent *e;

#ifdef AGX_KTAB_WIN
#error "the kernel driver defines no AGX_KTAB_WIN: this test must be built without it"
#endif
    e = agx_ktab_any(AGX_GPU_LIGHT_KERNEL);
    CHECK(e != NULL && e->len != 0 && e->cfg != NULL);
    CHECK(agx_ktab_any(AGX_WAKE_RESET_KERN_FALLBACK) == e); /* the wake reset's fallback is the same entry */
    CHECK(agx_ktab_any(0xfffff) == NULL);
}

TEST(light_compute_is_refused_by_the_dvfs_guard_before_anything_is_sent) {
    struct agx_gpu_light_job r;
    uint32_t nops;

    ensure_boot();
    CHECK(g.fw.res[AGX_FWRES_T1].va != NULL && g.fw.res[AGX_FWRES_CFG].va != NULL);
    script = SCRIPT_NONE;
    nops = g.nops;
    unsafe_on();
    log_reset();
    CHECK_EQ(agx_gpu_light_compute(&g, AGX_GPU_LIGHT_KERNEL, 5, &r), AGX_EPOLICY);
    unsafe_off();
    CHECK_EQ(r.outcome, AGX_GPU_JOB_NOT_SENT);
    CHECK_EQ(g.nops, nops);
    CHECK(strstr(logtext, "kick refused by the DVFS guard") != NULL && strstr(logtext, "UNSAFE") != NULL);
}

static uint32_t delay_lim1, delay_pwrmgt;
static unsigned delay_calls;

/* what the controller "does" during the guard's 2 ms wait: LIM1 and PWRMGT of the config block change */
static void delay_changes_cfg(fake_os *fo)
{
    uint8_t *c = agx_gpu_dvfs_cfg(&g);

    if (delay_calls++ == 0) {
        put32(c + AGX_DVFS_CFG_LIM1, delay_lim1);
        put32(c + AGX_DVFS_CFG_PWRMGT, delay_pwrmgt);
    }
}

TEST(guard_reads_lim1_and_pwrmgt_after_the_2_ms_delay_as_the_monitors_guard_did) {
    struct agx_gpu_verdict v;
    uint8_t *c;

    ensure_boot();
    script = SCRIPT_NONE;
    unsafe_on(); /* quantum != 0, so the guard measures the tick over a 2 ms delay */
    c = agx_gpu_dvfs_cfg(&g);
    put32(c + AGX_DVFS_CFG_LIM1, 0);
    put32(c + AGX_DVFS_CFG_PWRMGT, 0);
    delay_lim1 = 7;
    delay_pwrmgt = 9;
    delay_calls = 0;
    fw_udelay = delay_changes_cfg;
    (void)agx_gpu_dvfs_guard(&g, 0, &v);
    fw_udelay = NULL;
    CHECK(delay_calls >= 1);
    unsafe_off();
    CHECK(v.ticked);
    CHECK_EQ(v.lim1, 7); /* the old monitor guard read both words after the delay (4df5c5a2: agx_fwboot.c dvfs_guard) */
    CHECK_EQ(v.pwrmgt, 9);
}

TEST(light_render_is_refused_by_the_dvfs_guard_before_anything_is_staged_or_kicked) {
    struct agx_gpu_light_render r;
    size_t n = rpl_synth();
    uint64_t ts0, ts1;

    ensure_boot();
    script = SCRIPT_NONE;
    ts0 = g.rnd.ts[0];
    ts1 = g.rnd.ts[1];
    unsafe_on();
    log_reset();
    CHECK_EQ(agx_gpu_light_render(&g, rpl_img, n, NULL, 0, 9, 5, &r), AGX_EPOLICY);
    unsafe_off();
    CHECK_EQ(r.outcome, AGX_GPU_JOB_NOT_SENT);
    CHECK(!r.done);
    CHECK(g.rnd.ts[0] == ts0 && g.rnd.ts[1] == ts1);
    CHECK(strstr(logtext, "render: kick refused by the DVFS guard") != NULL);
}

/* ---- agx_gpu_submit_render ---- */

#define U_BASE 0u
#define U_TOP (1ull << 41)
static uint8_t blob[AGX_SUBMIT_PRIV_MAX];
static size_t blob_len;

static agx_submit_limits limits(void)
{
    agx_submit_limits l = {U_BASE, U_TOP, AGX_UMD_USC_EXEC_BASE, 8, AGX_SUBMIT_SIZE(8), 0};

    return l;
}

/* the record head of the synthetic scene of rpl_synth(): stream at 0x18000 (user word 0), shaders in the USC window, the 64 x 64 compressed target of the 0x8000-byte render
 * target segment; the user block is the container's own (its words are captured VAs, which mode 1 keeps) */
static void head_synth(agx_cmd_render *r)
{
    memset(r, 0, sizeof *r);
    r->hdr.render_barrier = AGX_SUBMIT_NO_BARRIER;
    r->hdr.compute_barrier = AGX_SUBMIT_NO_BARRIER;
    r->vdm_stream.va = 0x18000;
    r->vdm_stream.size = 0x100;
    r->shaders.va = 0x10000118000ull;
    r->shaders.size = 0x400;
    r->color.va = 0x10000080000ull;
    r->color.size_bytes = 0x8000;
    r->color.width = 64;
    r->color.height = 64;
    r->color.pitch_bytes = 256;
    r->color.format = AGX_FMT_RGBA8_UNORM;
    r->color.samples = 1;
    r->color.layers = 1;
    r->color.layout = AGX_LAYOUT_COMPRESSED;
    r->load_action = AGX_LOAD_CLEAR;
    r->utile_w = 32;
    r->utile_h = 32;
}

static const uint8_t *user_synth(void)
{
    uint32_t off;

    memcpy(&off, rpl_img + 0x18, 4);
    return rpl_img + off;
}

static void blob_build(unsigned passes)
{
    agx_submit_builder b;
    agx_cmd_render r;

    head_synth(&r);
    CHECK_EQ(agx_submit_begin(&b, blob, sizeof blob, AGX_UMD_USC_EXEC_BASE), 0);
    for (unsigned i = 0; i < passes; i++)
        CHECK_EQ(agx_submit_add_render(&b, &r, user_synth()), 0);
    CHECK_EQ(agx_submit_finish(&b, &blob_len), 0);
    CHECK_EQ(blob_len, AGX_SUBMIT_SIZE(passes));
}

static void patch(size_t off, const void *v, size_t n) { memcpy(blob + off, v, n); }
static void patch16(size_t off, uint16_t v) { patch(off, &v, 2); }
static void patch32(size_t off, uint32_t v) { patch(off, &v, 4); }
static void patch64(size_t off, uint64_t v) { patch(off, &v, 8); }
#define REC(k) (32u + (k) * AGX_RENDER_REC_BYTES)

/* a staged context with the synthetic container (mode 1, the arena), the knobs reset, GROW set as asked, the partial latch cleared */
static uint64_t submit_expose; /* PM_EXPOSE for the next submit_ctx (set before the stage: the knobs of the record start from the ones of before it); 0 = unset */
static void submit_ctx(uint64_t grow)
{
    size_t n = rpl_synth();

    ensure_boot();
    CHECK(g.rnd.allocated);
    script = SCRIPT_SUBMIT;
    g.selfstop_off = 0; /* KMDLATCH: default on; the tests that preset REC_ST at the entry switch it off */
    inject_s2_54 = inject_s1_70 = 0;
    inject_mmu_st = inject_mmu_aw = 0;
    inject_mmu_after = 0;
    fake_os_set64(&f, GFX + AGX_GFX_OFF_MMU_FAULT_STAT, 0);
    fake_os_set64(&f, GFX + AGX_GFX_OFF_MMU_FAULT_ADDR, 0);
    ev6_during_job = 0;
    submit_hang = rec_deaf = fault_once = rec_clears = fw_stops = 0;
    g.dev.rtkit->trace = 0; /* a recovery whose stop was never answered leaves it on (agx_gpu_recover returns before it clears it) */
    if (g.fw1.dev.rtkit != NULL)
        g.fw1.dev.rtkit->trace = 0;
    agx_rnd_cfg_reset(&g.rnd.cfg);
    if (grow)
        CHECK_EQ(agx_rnd_cfg_set(&g.rnd.cfg, AGX_RK_GROW, grow), AGX_OK);
    if (submit_expose) { /* the knobs say what the allocation is (the reset above dropped PM_BLOCKS, which the allocation was made from) */
        CHECK_EQ(agx_rnd_cfg_set(&g.rnd.cfg, AGX_RK_PM_BLOCKS, g.rnd.b[AGX_RB_PMB].bytes / 0x80000u), AGX_OK);
        CHECK_EQ(agx_rnd_cfg_set(&g.rnd.cfg, AGX_RK_PM_EXPOSE, submit_expose), AGX_OK);
    }
    g.partial_latched = g.latch_hung = 0;
    CHECK_EQ(agx_gpu_render_stage(&g, rpl_img, n, 1), AGX_OK);
    CHECK(g.rnd.rpl.on);
    log_reset();
}

TEST(submit_runs_one_pass_from_the_blob_and_derives_the_knobs_from_the_inline_user_block) {
    struct agx_gpu_submit_res r;
    agx_submit_limits l = limits();
    uint32_t j0;
    uint64_t ts0;

    submit_ctx(0);
    blob_build(1);
    j0 = g.rnd.job_n;
    ts0 = g.rnd.ts[0];
    CHECK_EQ(agx_rnd_cfg_set(&g.rnd.cfg, AGX_RK_PM_EXPOSE, 7), AGX_OK); /* set after the stage: the record starts from the knobs of before the stage, this one is gone */
    CHECK_EQ(agx_gpu_submit_render(&g, blob, blob_len, &l, 20, &r), AGX_OK);
    CHECK_EQ(r.why, AGX_SUBMIT_WHY_NONE);
    CHECK_EQ(r.vstatus, AGX_SUBMIT_OK);
    CHECK_EQ(r.passes, 1);
    CHECK_EQ(r.passes_done, 1);
    CHECK(r.job.sent && r.job.done);
    CHECK(!r.latched_now && !g.partial_latched);
    CHECK_EQ(g.rnd.job_n, j0 + 1);
    CHECK_EQ(g.rnd.val_ta, 0x5a5a1000u + 2 * (j0 + 1)); /* the stamp base follows the job number */
    CHECK_EQ(g.rnd.ts[0], ts0 + 1);
    CHECK(!g.rnd.cfg.set[AGX_RK_PM_EXPOSE]);
    CHECK(g.rnd.cfg.set[AGX_RK_RT_W] && g.rnd.cfg.v[AGX_RK_RT_W] == 64 && g.rnd.cfg.v[AGX_RK_RT_H] == 64); /* user block +0x498 */
    CHECK(g.rnd.cfg.set[AGX_RK_RT_VA] && g.rnd.cfg.v[AGX_RK_RT_VA] == 0x10000080000ull);
    CHECK(g.rnd.cfg.set[AGX_RK_REPLAY] && g.rnd.cfg.v[AGX_RK_REPLAY] == 1);
    CHECK(memcmp(g.rnd.rpl.rec, user_synth(), AGX_USER_BLOCK_BYTES) == 0);
    CHECK(!g.rnd.cfg.set[AGX_RK_SKIP_TA] && !g.rnd.cfg.set[AGX_RK_SKIP_3D]);
    CHECK(g.rnd.queues); /* registered again where the type-4 test of the light job dropped them, or still there */
}

/* ---- M2: agx_gpu_submit_render_proc: the process's mapped extents as the staged view ---- */
static struct agx_vmap pvm;
static unsigned cache_calls[2];
static void cache_cb(void *ctx, const struct agx_vmap_ext *e, unsigned n, int phase)
{
    (void)ctx;
    CHECK(n == pvm.n && e == pvm.e);
    cache_calls[phase]++;
}

/* the synthetic scene's three segments as a WDDM process would have mapped them: the low one through the alias window (the UMD's VA + AGX_M2_LOW_ALIAS_BASE), the other two where the layout has them */
static void proc_vm(_Bool with_rt)
{
    agx_vmap_init(&pvm);
    CHECK_EQ(agx_vmap_add(&pvm, AGX_M2_LOW_ALIAS_BASE + 0x18000, 0x900040000ull, 0x4000), AGX_OK);
    CHECK_EQ(agx_vmap_add(&pvm, 0x10000118000ull, 0x900050000ull, 0x4000), AGX_OK);
    if (with_rt)
        CHECK_EQ(agx_vmap_add(&pvm, 0x10000080000ull, 0x900060000ull, 0x8000), AGX_OK);
    cache_calls[0] = cache_calls[1] = 0;
}

/* the instance as a WDDM context has it: no replay stage at all (the one the helper made is dropped; its UAT mappings stay, nothing here reads them) */
static void proc_ctx(void)
{
    recoveries = 0;
    recover_cycles = 1;
    submit_expose = 0;
    rec_clears = fw_stops = 0;
    g.rnd.grow_fallback = 0;
    g.rnd.exposed = 0;
    submit_ctx(0);
    CHECK_EQ(agx_rnd_replay_off(&g.dev, &g.mm, &g.rnd), AGX_OK);
    CHECK(!g.rnd.rpl.on);
    g.rnd.rpl.ext_pre_ok = 0;
    log_reset();
}

TEST(m2_proc_submit_stages_the_extents_runs_the_pass_and_drops_the_staging) {
    struct agx_gpu_submit_res r;
    agx_submit_limits l = limits();
    uint32_t j0;
    struct agx_rnd_cfg pre;

    proc_ctx();
    proc_vm(1);
    blob_build(1);
    pre = g.rnd.cfg;
    j0 = g.rnd.job_n;
    CHECK_EQ(agx_gpu_submit_render_proc(&g, NULL, &pvm, cache_cb, NULL, blob, blob_len, &l, 20, &r), AGX_OK);
    CHECK_EQ(r.why, AGX_SUBMIT_WHY_NONE);
    CHECK_EQ(r.passes_done, 1);
    CHECK(r.job.sent && r.job.done);
    CHECK_EQ(g.rnd.job_n, j0 + 1);
    CHECK(cache_calls[0] == 1 && cache_calls[1] == 1); /* clean before the kick, invalidate after the job */
    CHECK(!g.rnd.rpl.on && g.rnd.rpl.nseg == 0);
    CHECK(memcmp(&g.rnd.cfg, &g.rnd.rpl.cfg_pre, sizeof pre) == 0); /* the knobs the user block derived are gone again */
    CHECK(memcmp(&pre, &g.rnd.rpl.cfg_pre, sizeof pre) == 0);
    /* a second submission starts from the same pristine knobs and runs the same way */
    CHECK_EQ(agx_gpu_submit_render_proc(&g, NULL, &pvm, cache_cb, NULL, blob, blob_len, &l, 20, &r), AGX_OK);
    CHECK_EQ(g.rnd.job_n, j0 + 2);
    CHECK(cache_calls[0] == 2 && cache_calls[1] == 2);
}

/* INTEGRATION.md 029 (CacheScope bit 1): a render blob with a range table: the clean covers the clean ranges only (a low-window range at its alias VA), the invalidate the whole extents of the colour target
 * and of the inval ranges. Without bit 1, or without a table, every extent in both phases as before */
static struct agx_vmap_ext scoped_seen[2][8];
static unsigned scoped_n[2];
static void cache_cb_scoped(void *ctx, const struct agx_vmap_ext *e, unsigned n, int phase)
{
    (void)ctx;
    for (unsigned i = 0; i < n && scoped_n[phase] < 8; i++)
        scoped_seen[phase][scoped_n[phase]++] = e[i];
}

TEST(m2_proc_submit_with_a_range_table_cleans_the_ranges_and_invalidates_the_targets_under_cache_scope_bit_1) {
    struct agx_gpu_submit_res r;
    agx_submit_limits l = limits();
    agx_va_range clean = { 0x18000, 0x1000, 0 };
    size_t nl = 0;

    l.max_total_size = AGX_SUBMIT_PRIV_MAX;
    proc_ctx();
    proc_vm(1);
    blob_build(1);
    CHECK_EQ(agx_submit_add_ranges(blob, sizeof blob, blob_len, &clean, 1, NULL, 0, &nl), 0);
    CHECK_EQ(agx_submit_validate(blob, nl, &l), AGX_SUBMIT_OK);
    blob_len = nl;
    g.cache_scope = 3;
    scoped_n[0] = scoped_n[1] = 0;
    CHECK_EQ(agx_gpu_submit_render_proc(&g, NULL, &pvm, cache_cb_scoped, NULL, blob, blob_len, &l, 20, &r), AGX_OK);
    CHECK(r.scoped);
    CHECK_EQ(scoped_n[0], 1u);
    CHECK_EQ(scoped_seen[0][0].va, AGX_M2_LOW_ALIAS_BASE + 0x18000);           /* the low pool at its alias VA, only the 0x1000 bytes named */
    CHECK_EQ(scoped_seen[0][0].bytes, 0x1000u);
    CHECK_EQ(scoped_seen[0][0].pa, 0x900040000ull);
    CHECK_EQ(scoped_n[1], 1u);
    CHECK_EQ(scoped_seen[1][0].va, 0x10000080000ull);                          /* the colour target's extent, whole */
    CHECK_EQ(scoped_seen[1][0].bytes, 0x8000u);
    CHECK_EQ(r.c0_bytes, 0x1000u);
    g.cache_scope = 1;                                                          /* bit 1 off: the table changes nothing */
    scoped_n[0] = scoped_n[1] = 0;
    CHECK_EQ(agx_gpu_submit_render_proc(&g, NULL, &pvm, cache_cb_scoped, NULL, blob, blob_len, &l, 20, &r), AGX_OK);
    CHECK(!r.scoped);
    CHECK_EQ(scoped_n[0], 3u);
    CHECK_EQ(scoped_n[1], 3u);
    g.cache_scope = 0;
    blob_build(1);
}

/* PERF.md section 8 (CacheScope bit 2): a scoped render blob with AGX_SUBMIT_FLAGS_INVAL_DEFER hands its invalidate to the hook as phase 2 (the glue keeps it for the settle escape); without bit 2
 * the flag changes nothing (phase 1); the validator takes the flag only with a table and only on a render blob */
static struct agx_vmap_ext defer_seen[3][8];
static unsigned defer_n[3];
static void cache_cb_defer(void *ctx, const struct agx_vmap_ext *e, unsigned n, int phase)
{
    (void)ctx;
    for (unsigned i = 0; i < n && phase >= 0 && phase < 3 && defer_n[phase] < 8; i++)
        defer_seen[phase][defer_n[phase]++] = e[i];
}

TEST(m2_proc_submit_with_inval_defer_hands_the_target_invalidate_over_as_phase_2_under_cache_scope_bit_2) {
    struct agx_gpu_submit_res r;
    agx_submit_limits l = limits();
    agx_va_range clean = { 0x18000, 0x1000, 0 };
    size_t nl = 0;

    l.max_total_size = AGX_SUBMIT_PRIV_MAX;
    proc_ctx();
    proc_vm(1);
    blob_build(1);
    CHECK_EQ(agx_submit_set_render_flags(blob, blob_len, AGX_SUBMIT_FLAGS_INVAL_DEFER), -1);    /* no table yet */
    CHECK_EQ(agx_submit_add_ranges(blob, sizeof blob, blob_len, &clean, 1, NULL, 0, &nl), 0);
    blob_len = nl;
    CHECK_EQ(agx_submit_set_render_flags(blob, blob_len, AGX_SUBMIT_FLAGS_INVAL_DEFER), 0);
    CHECK_EQ(agx_submit_validate(blob, blob_len, &l), AGX_SUBMIT_OK);
    g.cache_scope = 7;
    memset(defer_n, 0, sizeof defer_n);
    CHECK_EQ(agx_gpu_submit_render_proc(&g, NULL, &pvm, cache_cb_defer, NULL, blob, blob_len, &l, 20, &r), AGX_OK);
    CHECK(r.scoped && r.deferred);
    CHECK_EQ(defer_n[0], 1u);                                                    /* the clean as before */
    CHECK_EQ(defer_n[1], 0u);                                                    /* nothing invalidated now */
    CHECK_EQ(defer_n[2], 1u);
    CHECK_EQ(defer_seen[2][0].va, 0x10000080000ull);                            /* the colour target's extent, for the settle */
    CHECK_EQ(defer_seen[2][0].bytes, 0x8000u);
    g.cache_scope = 3;                                                          /* bit 2 off: the invalidate runs after the job */
    memset(defer_n, 0, sizeof defer_n);
    CHECK_EQ(agx_gpu_submit_render_proc(&g, NULL, &pvm, cache_cb_defer, NULL, blob, blob_len, &l, 20, &r), AGX_OK);
    CHECK(r.scoped && !r.deferred);
    CHECK_EQ(defer_n[1], 1u);
    CHECK_EQ(defer_n[2], 0u);
    g.cache_scope = 0;
    blob_build(1);
}

TEST(icache_skip_needs_the_switch_and_a_render_blob_that_says_code_same) {
    struct agx_gpu *gg = calloc(1, sizeof *gg);

    blob_build(1);
    CHECK(!agx_gpu_icache_skip(gg, blob, blob_len));                           /* switch off, flag off */
    CHECK_EQ(agx_submit_set_render_flags(blob, blob_len, AGX_SUBMIT_FLAGS_CODE_SAME), 0);
    CHECK(!agx_gpu_icache_skip(gg, blob, blob_len));                           /* switch off */
    gg->icache_skip_same = 1;
    CHECK(agx_gpu_icache_skip(gg, blob, blob_len));
    CHECK(!agx_gpu_icache_skip(gg, blob, 8));                                  /* too short to hold a header */
    blob_build(1);
    CHECK(!agx_gpu_icache_skip(gg, blob, blob_len));                           /* flag off */
    free(gg);
}

TEST(m2_proc_submit_refuses_a_target_the_process_has_not_mapped_before_anything_is_sent) {
    struct agx_gpu_submit_res r;
    agx_submit_limits l = limits();
    uint32_t j0;
    uint64_t ts0;

    proc_ctx();
    proc_vm(0); /* no render target extent */
    blob_build(1);
    j0 = g.rnd.job_n;
    ts0 = g.rnd.ts[0];
    CHECK_EQ(agx_gpu_submit_render_proc(&g, NULL, &pvm, cache_cb, NULL, blob, blob_len, &l, 20, &r), AGX_EINVAL);
    CHECK_EQ(r.why, AGX_SUBMIT_WHY_RANGE);
    CHECK_EQ(g.rnd.job_n, j0);
    CHECK_EQ(g.rnd.ts[0], ts0);
    CHECK(!g.rnd.rpl.on);
}

/* MSKMD: the 16 live 4x submissions of PMSR3 (package 193, Wine multisample_resolve, 640 x 480 RGBA8 / BGRA8, descriptor one sample, user block samples 4, target 0x4c0000 = data 0x4b0000 + tag plane
 * 0x4000 + page rounding). tests/agxkmd_host/pmsr3/sNN.blob = the dumped blob, sNN.ext = the extents the process had mapped (va size per line; the low ones through the alias window). Before this change every
 * one was refused at the samples gate (why TARGET, refused_delta 16 on the hardware) */
static int pmsr3_load(unsigned k)
{
    char path[64];
    FILE *fp;
    uint64_t va, sz, pa = 0x900000000ull;

    snprintf(path, sizeof path, "pmsr3/s%02u.blob", k);
    fp = fopen(path, "rb");
    if (fp == NULL)
        return 0;
    blob_len = fread(blob, 1, sizeof blob, fp);
    fclose(fp);
    snprintf(path, sizeof path, "pmsr3/s%02u.ext", k);
    fp = fopen(path, "r");
    if (fp == NULL)
        return 0;
    proc_ctx();
    agx_vmap_init(&pvm);
    while (fscanf(fp, "%" SCNx64 " %" SCNx64, &va, &sz) == 2) {
        CHECK_EQ(agx_vmap_add(&pvm, va < AGX_M2_LOW_LIMIT ? va + AGX_M2_LOW_ALIAS_BASE : va, pa, sz), AGX_OK);
        pa += (sz + 0xffffu) & ~0xffffull;
    }
    fclose(fp);
    cache_calls[0] = cache_calls[1] = 0;
    return 1;
}

static agx_submit_limits pmsr3_limits(void)
{
    agx_submit_limits l = limits();

    l.max_total_size = AGX_SUBMIT_PRIV_MAX;
    return l;
}

TEST(mskmd_the_16_dumped_4x_submissions_of_pmsr3_pass_the_gate) {
    for (unsigned k = 1; k <= 16; k++) {
        struct agx_gpu_submit_res r;
        agx_submit_limits l = pmsr3_limits();
        agx_cmd_render head;

        CHECK(pmsr3_load(k));
        memcpy(&head, blob + REC(0), sizeof head);
        CHECK(head.color.width == 640 && head.color.height == 480 && head.color.samples == 1 && head.color.size_bytes == 0x4c0000);
        CHECK_EQ(agx_submit_validate(blob, blob_len, &l), AGX_SUBMIT_OK);
        CHECK_EQ(agx_gpu_submit_render_proc(&g, NULL, &pvm, cache_cb, NULL, blob, blob_len, &l, 20, &r), AGX_OK);
        CHECK_EQ(r.why, AGX_SUBMIT_WHY_NONE);
        CHECK_EQ(r.passes_done, 1);
        CHECK(r.job.sent && r.job.done);
    }
}

TEST(mskmd_a_4x_target_needs_data_times_samples_plus_the_tag_plane_behind_its_descriptor) {
    static const struct { uint64_t size; int ok; } c[] = {
        { 0x4b4000, 1 },  /* 640 * 480 * 4 * 4 = 0x4b0000 + tag 0x4000: exactly enough */
        { 0x4b3f80, 0 },  /* one 128-byte unit short of the tag plane */
        { 0x4b0000, 0 },  /* the data of four samples alone: no tag plane */
        { 0x12c000, 0 },  /* the one-sample size the old rule accepted */
    };

    for (unsigned i = 0; i < sizeof c / sizeof c[0]; i++) {
        struct agx_gpu_submit_res r;
        agx_submit_limits l = pmsr3_limits();
        uint32_t j0;

        CHECK(pmsr3_load(1));
        patch64(REC(0) + offsetof(agx_cmd_render, color) + offsetof(agx_target_desc, size_bytes), c[i].size);
        j0 = g.rnd.job_n;
        if (c[i].ok) {
            CHECK_EQ(agx_gpu_submit_render_proc(&g, NULL, &pvm, cache_cb, NULL, blob, blob_len, &l, 20, &r), AGX_OK);
            CHECK_EQ(g.rnd.job_n, j0 + 1);
        } else {
            CHECK_EQ(agx_gpu_submit_render_proc(&g, NULL, &pvm, cache_cb, NULL, blob, blob_len, &l, 20, &r), AGX_EINVAL);
            CHECK_EQ(r.why, AGX_SUBMIT_WHY_RANGE);
            CHECK_EQ(g.rnd.job_n, j0);   /* nothing was sent */
            CHECK(strstr(logtext, "samples included") != NULL);
        }
    }
}

TEST(mskmd_a_sample_word_that_is_not_a_captured_count_or_names_more_than_the_descriptor_holds_is_refused) {
    static const uint32_t words[] = { 3, 5, 16, 8, 2 };

    for (unsigned i = 0; i < sizeof words / sizeof words[0]; i++) {
        struct agx_gpu_submit_res r;
        agx_submit_limits l = pmsr3_limits();
        agx_status st;
        uint32_t j0;

        CHECK(pmsr3_load(1));
        patch32(REC(0) + 152 + 0x848, words[i]);
        j0 = g.rnd.job_n;
        st = agx_gpu_submit_render_proc(&g, NULL, &pvm, cache_cb, NULL, blob, blob_len, &l, 20, &r);
        if (words[i] == 2) { /* 2x needs less than the 4x descriptor holds, and r_ms2 is captured: accepted by the gate (the word list of the validator decides the rest) */
            CHECK(st == AGX_OK || r.vstatus != AGX_SUBMIT_OK);
        } else if (words[i] == 8) { /* 8 * 0x12c000 = 0x960000 > 0x4c0000: the descriptor is too small for 8x */
            CHECK(st != AGX_OK);
            CHECK_EQ(g.rnd.job_n, j0);
        } else { /* not a count a capture has: the validator's value list or the gate refuses it, nothing is sent */
            CHECK(st != AGX_OK);
            CHECK_EQ(g.rnd.job_n, j0);
        }
    }
}

TEST(mskmd_a_4x_target_the_process_has_not_fully_mapped_is_refused_before_anything_is_sent) {
    struct agx_gpu_submit_res r;
    agx_submit_limits l = pmsr3_limits();
    uint32_t j0;

    CHECK(pmsr3_load(1));
    patch64(REC(0) + offsetof(agx_cmd_render, color) + offsetof(agx_target_desc, size_bytes), 0x4c0000 + 0x10000); /* one page more than the process mapped behind the surface */
    j0 = g.rnd.job_n;
    CHECK_EQ(agx_gpu_submit_render_proc(&g, NULL, &pvm, cache_cb, NULL, blob, blob_len, &l, 20, &r), AGX_EINVAL);
    CHECK_EQ(r.why, AGX_SUBMIT_WHY_RANGE);
    CHECK_EQ(g.rnd.job_n, j0);
}

/* the dumped blobs carry the UMD's range table (flag RANGES): its inval list names the resolve destination (data + tag plane, 0x144000) and the multisampled target (0x4c0000), both whole */
TEST(mskmd_the_invalidate_of_a_4x_pass_covers_the_whole_multisampled_target_and_the_resolve_destination) {
    struct agx_gpu_submit_res r;
    agx_submit_limits l = pmsr3_limits();

    CHECK(pmsr3_load(1));
    CHECK_EQ(agx_submit_validate(blob, blob_len, &l), AGX_SUBMIT_OK);
    g.cache_scope = 3;
    scoped_n[0] = scoped_n[1] = 0;
    CHECK_EQ(agx_gpu_submit_render_proc(&g, NULL, &pvm, cache_cb_scoped, NULL, blob, blob_len, &l, 20, &r), AGX_OK);
    CHECK(r.scoped);
    CHECK_EQ(scoped_n[1], 2u);
    for (unsigned i = 0; i < 2; i++) { /* the target's descriptor extent (data of 4 samples + tag plane) and the resolve destination of the UMD's table (data + tag plane), each whole (the extent the process mapped), in extent order */
        const struct agx_vmap_ext *e = &scoped_seen[1][i];

        CHECK((e->va == 0x7280030000ull && e->bytes >= 0x4c0000u) || /* the process's extent, merged with the page that follows it */ (e->va == 0x10009000000ull && e->bytes == 0x144000u));
    }
    CHECK(scoped_seen[1][0].va != scoped_seen[1][1].va);
    g.cache_scope = 0;
}

/* DWMSEG.md: nothing mapped is still a named refusal (why STAGE); an extent that sticks out of the alias window is no longer a refusal of the whole process: the translation layer mapped it at its
 * own VA only (agx_ptxlat.c map_run), so it covers that VA and not the low one, and the job is refused only because its ranges are not mapped (why RANGE) */
TEST(m2_proc_submit_without_mapped_memory_is_a_named_refusal_and_an_alias_that_sticks_out_counts_at_its_own_va_only) {
    struct agx_gpu_submit_res r;
    agx_submit_limits l = limits();
    const uint64_t out = AGX_M2_LOW_ALIAS_BASE + AGX_M2_LOW_LIMIT - 0x4000;

    proc_ctx();
    agx_vmap_init(&pvm);
    blob_build(1);
    CHECK_EQ(agx_gpu_submit_render_proc(&g, NULL, &pvm, NULL, NULL, blob, blob_len, &l, 20, &r), AGX_EUNRESOLVED);
    CHECK_EQ(r.why, AGX_SUBMIT_WHY_STAGE);
    CHECK_EQ(agx_vmap_add(&pvm, out, 0x900000000ull, 0x8000), AGX_OK); /* half in, half out of the alias window */
    CHECK(agx_vmap_covers_gpu(&pvm, out, 0x8000));
    CHECK(!agx_vmap_covers_gpu(&pvm, agx_m2_alias_to_low(out), 0x4000));
    CHECK_EQ(agx_gpu_submit_render_proc(&g, NULL, &pvm, NULL, NULL, blob, blob_len, &l, 20, &r), AGX_EINVAL);
    CHECK_EQ(r.why, AGX_SUBMIT_WHY_RANGE);
    CHECK(!g.rnd.rpl.on && g.rnd.rpl.pvm == NULL);
    CHECK_EQ(agx_gpu_submit_render_proc(&g, NULL, NULL, NULL, NULL, blob, blob_len, &l, 20, &r), AGX_EINVAL);
}

/* DWMSEG.md: the coverage rule of a process submission */
TEST(vmap_covers_gpu_follows_the_process_tables_extents_at_their_va_alias_extents_also_low_and_no_gaps) {
    struct agx_vmap m;

    agx_vmap_init(&m);
    CHECK(!agx_vmap_covers_gpu(&m, 0x10000000000ull, 1));
    CHECK(agx_vmap_covers_gpu(&m, 0x10000000000ull, 0)); /* an empty range */
    CHECK(!agx_vmap_covers_gpu(NULL, 0x10000000000ull, 1));
    CHECK_EQ(agx_vmap_add(&m, 0x6280010000ull, 0x910000000ull, 0x10000), AGX_OK);      /* a VA VidMm chose (110: the completion buffer) */
    CHECK_EQ(agx_vmap_add(&m, 0x6280020000ull, 0x930000000ull, 0x10000), AGX_OK);      /* touches it in VA, not in PA: a second extent */
    CHECK_EQ(m.n, 2u);
    CHECK(agx_vmap_covers_gpu(&m, 0x6280010000ull, 0x20000));                          /* across the two */
    CHECK(agx_vmap_covers_gpu(&m, 0x628001fff0ull, 0x20));
    CHECK(!agx_vmap_covers_gpu(&m, 0x6280010000ull, 0x20001));                         /* one byte past */
    CHECK(!agx_vmap_covers_gpu(&m, 0x628000ffffull, 2));                               /* one byte before */
    CHECK(!agx_vmap_covers_gpu(&m, 0xffffffffffffff00ull, 0x200));                     /* wraps */
    CHECK_EQ(agx_vmap_add(&m, AGX_M2_LOW_ALIAS_BASE + 0x18000, 0x940000000ull, 0x4000), AGX_OK);
    CHECK(agx_vmap_covers_gpu(&m, 0x18000, 0x4000));                                   /* the low VA it was written to */
    CHECK(agx_vmap_covers_gpu(&m, AGX_M2_LOW_ALIAS_BASE + 0x18000, 0x4000));           /* and its own VA */
    CHECK(!agx_vmap_covers_gpu(&m, 0x18000, 0x4001));
    CHECK(!agx_vmap_covers_gpu(&m, 0x14000, 0x4000));
}

/* DWMSEG.md, agx-int-110 DisplayMode 3: DWM's process had 66..75 extents that made more than AGX_RPL_MAXSEG (40) VA-disjoint runs, and every one of its submits from fence 7 on was refused before the
 * firmware (`submit refused: the process has 72 mapped extent(s) that make -1 staged segment(s) (limit 40)`, why 18, reported COMPLETED unrun). The list here is shaped like the logged one: the
 * synthetic scene's three layout extents, the low pools at the alias window (0x3000010000.., touching runs), GPU-only shared surfaces of the swapchain window one 64 KiB allocation each with the
 * UMD's 64 KiB gap (swap_window_try: span = size + one page; 0x1000ea00000.. 0x1000eff0000 in the crumbs), and VA VidMm chose after the driver's range-6 reservations (0x6280000000.., the
 * per-context completion buffer at 0x6280010000, 0x7280000000..). The job must run: the GPU walks the process's own tables, the count of runs is no limit. */
static unsigned vm_runs(const struct agx_vmap *m)
{
    unsigned n = 0;

    for (unsigned i = 0; i < m->n; i++)
        if (i == 0 || m->e[i - 1].va + m->e[i - 1].bytes != m->e[i].va)
            n++;
    return n;
}

static void dwm110_vm(void)
{
    uint64_t pa = 0xa00000000ull;

    proc_vm(1);
    for (unsigned i = 0; i < 6; i++) /* low pools through the alias window: touching in VA, scattered in PA */
        CHECK_EQ(agx_vmap_add(&pvm, AGX_M2_LOW_ALIAS_BASE + 0x40000 + 0x10000ull * i, pa += 0x100000, 0x10000), AGX_OK);
    for (unsigned i = 0; i < 46; i++) /* swapchain-window surfaces: 64 KiB each, a 64 KiB gap between them */
        CHECK_EQ(agx_vmap_add(&pvm, 0x1000ea00000ull + 0x20000ull * i, pa += 0x100000, 0x10000), AGX_OK);
    CHECK_EQ(agx_vmap_add(&pvm, 0x6280000000ull, pa += 0x100000, 0x4000), AGX_OK);   /* the device's 0x90-byte buffer (kmt: lock ... gpu_va 0x6280000000 size 0x4000) */
    CHECK_EQ(agx_vmap_add(&pvm, 0x6280010000ull, pa += 0x100000, 0x10000), AGX_OK);  /* the completion buffer of a context */
    for (unsigned i = 0; i < 10; i++) /* other VidMm-chosen VAs (0x6280030000 n 16, 0x6280080000 n 64, 0x6281ec0000 n 320, 0x62844c0000 ..) */
        CHECK_EQ(agx_vmap_add(&pvm, 0x6280030000ull + 0x100000ull * i, pa += 0x100000, 0x10000 * (i + 1)), AGX_OK);
    CHECK_EQ(agx_vmap_add(&pvm, 0x7280000000ull, pa += 0x100000, 0x4000), AGX_OK);
    CHECK_EQ(agx_vmap_add(&pvm, 0x7280010000ull, pa += 0x100000, 0x10000), AGX_OK);
    CHECK_EQ(agx_vmap_add(&pvm, 0x72800c0000ull, pa += 0x100000, 0x80000), AGX_OK);
    CHECK_EQ(agx_vmap_add(&pvm, 0x7280160000ull, pa += 0x100000, 0x20000), AGX_OK);
    CHECK_EQ(agx_vmap_add(&pvm, 0x8280000000ull, pa += 0x100000, 0x10000), AGX_OK);
    CHECK_EQ(pvm.n, 72u);
    CHECK(vm_runs(&pvm) > AGX_RPL_MAXSEG); /* the shape that made proc_stage_segments return -1 */
}

TEST(m2_proc_submit_runs_a_job_of_a_process_with_dwm_110s_72_extents_in_more_than_40_va_runs) {
    struct agx_gpu_submit_res r;
    agx_submit_limits l = limits();
    uint32_t j0;

    proc_ctx();
    dwm110_vm();
    blob_build(1);
    j0 = g.rnd.job_n;
    CHECK_EQ(agx_gpu_submit_render_proc(&g, NULL, &pvm, cache_cb, NULL, blob, blob_len, &l, 20, &r), AGX_OK);
    CHECK_EQ(r.why, AGX_SUBMIT_WHY_NONE);
    CHECK_EQ(r.passes_done, 1);
    CHECK(r.job.sent && r.job.done);
    CHECK_EQ(g.rnd.job_n, j0 + 1);
    CHECK(!g.rnd.rpl.on && g.rnd.rpl.nseg == 0 && g.rnd.rpl.pvm == NULL);
    CHECK(strstr(logtext, "submit refused") == NULL);
    /* DWMHANG.md Q4: the kick left a snapshot of the pass and of the process's extents for the hang report (the list itself is gone: pvm is NULL again) */
    CHECK_EQ(g.jsnap.valid, 1);
    CHECK_EQ(g.jsnap.job_n, j0 + 1);
    CHECK_EQ(g.jsnap.pass_count, 1);
    CHECK_EQ(g.jsnap.next, pvm.n);
    CHECK_EQ(g.jsnap.ext_va[0], pvm.e[0].va);
    CHECK(pvm.n > AGX_JOBSNAP_EXT); /* 72: the count is kept, the list is cut at 64 */
    CHECK_EQ(g.jsnap.ext_bytes[AGX_JOBSNAP_EXT - 1], pvm.e[AGX_JOBSNAP_EXT - 1].bytes);
    {
        agx_cmd_render h;

        agx_abi_copy(&h, g.jsnap.head, sizeof h);
        CHECK(memcmp(g.jsnap.head, blob + sizeof(agx_submit_hdr), sizeof h) == 0);
        CHECK_EQ(g.jsnap.addr[0], h.vdm_stream.va); /* user word 0 is the stream VA (agx_submit_validate) */
    }
}

TEST(m2_proc_submit_does_not_mix_with_a_replay_stage) {
    struct agx_gpu_submit_res r;
    agx_submit_limits l = limits();

    submit_ctx(0); /* the replay stage is ON */
    proc_vm(1);
    blob_build(1);
    CHECK_EQ(agx_gpu_submit_render_proc(&g, NULL, &pvm, NULL, NULL, blob, blob_len, &l, 20, &r), AGX_EPOLICY);
    CHECK(g.rnd.rpl.on); /* untouched */
}

/* F9 of review 2: the per-submission copy of the blob is scratch memory (the OS layer's pool), not contiguous DMA memory */
TEST(submit_copies_the_blob_into_pool_memory_not_coherent_memory) {
    struct agx_gpu_submit_res r;
    agx_submit_limits l = limits();
    unsigned pa0, pf0, live0;

    submit_ctx(0);
    blob_build(1);
    pa0 = f.pool_allocs;
    pf0 = f.pool_frees;
    live0 = f.live_allocs;
    CHECK_EQ(agx_gpu_submit_render(&g, blob, blob_len, &l, 20, &r), AGX_OK);
    CHECK_EQ(f.pool_allocs, pa0 + 1);
    CHECK_EQ(f.pool_frees, pf0 + 1); /* and freed again, on the success path */
    CHECK_EQ(f.live_allocs, live0);
    blob_build(1); /* a refusal frees it too */
    patch32(0, 0x12345678u);
    CHECK_EQ(agx_gpu_submit_render(&g, blob, blob_len, &l, 20, &r), AGX_EINVAL);
    CHECK_EQ(f.pool_allocs, pa0 + 2);
    CHECK_EQ(f.pool_frees, pf0 + 2);
    CHECK_EQ(f.live_allocs, live0);
}

TEST(submit_knobs_equal_what_the_replay_path_derives_from_the_same_user_block) {
    struct agx_gpu_submit_res r;
    agx_submit_limits l = limits();
    struct agx_rnd_cfg replay_cfg;

    submit_ctx(0);
    replay_cfg = g.rnd.cfg; /* the knobs the stage left: the replay path's result for this container */
    blob_build(1);
    CHECK_EQ(agx_gpu_submit_render(&g, blob, blob_len, &l, 20, &r), AGX_OK);
    for (unsigned i = 0; i < AGX_RK_COUNT; i++)
        if (i != AGX_RK_SKIP_TA && i != AGX_RK_SKIP_3D) {
            CHECK_EQ(g.rnd.cfg.set[i], replay_cfg.set[i]);
            CHECK_EQ(g.rnd.cfg.v[i], replay_cfg.v[i]);
        }
}

TEST(submit_runs_every_pass_of_a_two_pass_blob_one_job_pair_each) {
    struct agx_gpu_submit_res r;
    agx_submit_limits l = limits();
    uint32_t j0;
    uint64_t ts0;

    submit_ctx(0);
    blob_build(2);
    j0 = g.rnd.job_n;
    ts0 = g.rnd.ts[1];
    CHECK_EQ(agx_gpu_submit_render(&g, blob, blob_len, &l, 20, &r), AGX_OK);
    CHECK_EQ(r.passes, 2);
    CHECK_EQ(r.passes_done, 2);
    CHECK_EQ(g.rnd.job_n, j0 + 2);
    CHECK_EQ(g.rnd.ts[1], ts0 + 2);
}

TEST(submit_refuses_a_bad_blob_in_every_validator_class_and_kicks_nothing) {
    struct agx_gpu_submit_res r;
    agx_submit_limits l = limits();
    uint64_t ts0, ts1;
    uint32_t j0;
    static const struct {
        const char *what;
        agx_submit_status want;
    } cases[] = {
        {"magic", AGX_SUBMIT_E_MAGIC},          {"version", AGX_SUBMIT_E_VERSION},      {"hdr_size", AGX_SUBMIT_E_HDR_SIZE},    {"flags", AGX_SUBMIT_E_FLAGS},
        {"pass_count", AGX_SUBMIT_E_PASS_COUNT}, {"total_size", AGX_SUBMIT_E_TOTAL_SIZE}, {"usc_base", AGX_SUBMIT_E_USC_BASE},  {"cmd_type", AGX_SUBMIT_E_CMD_TYPE},
        {"cmd_size", AGX_SUBMIT_E_CMD_SIZE},    {"barrier", AGX_SUBMIT_E_BARRIER},      {"range", AGX_SUBMIT_E_RANGE},          {"align", AGX_SUBMIT_E_ALIGN},
        {"overlap", AGX_SUBMIT_E_OVERLAP},      {"target", AGX_SUBMIT_E_TARGET},        {"load_action", AGX_SUBMIT_E_LOAD_ACTION}, {"shader_window", AGX_SUBMIT_E_SHADER_WINDOW},
        {"layout", AGX_SUBMIT_E_LAYOUT},        {"user_addr", AGX_SUBMIT_E_USER_ADDR},  {"user_stream", AGX_SUBMIT_E_USER_STREAM},
        {"user_zero", AGX_SUBMIT_E_USER_ZERO},  {"user_addr_zero", AGX_SUBMIT_E_USER_ADDR_ZERO}, {"user_value", AGX_SUBMIT_E_USER_VALUE}, /* F10 of review 2: through the core, too */
    };

    submit_ctx(0);
    ts0 = g.rnd.ts[0];
    ts1 = g.rnd.ts[1];
    j0 = g.rnd.job_n;
    for (unsigned i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        blob_build(1);
        switch (cases[i].want) {
        case AGX_SUBMIT_E_MAGIC: patch32(0, 0x12345678u); break;
        case AGX_SUBMIT_E_VERSION: patch16(4, 1); break;
        case AGX_SUBMIT_E_HDR_SIZE: patch16(6, 40); break;
        case AGX_SUBMIT_E_FLAGS: patch32(24, 2); break;
        case AGX_SUBMIT_E_PASS_COUNT: patch32(8, 0); break;
        case AGX_SUBMIT_E_TOTAL_SIZE: patch32(12, (uint32_t)blob_len + 8); break;
        case AGX_SUBMIT_E_USC_BASE: patch64(16, AGX_UMD_USC_EXEC_BASE + 0x1000); break;
        case AGX_SUBMIT_E_CMD_TYPE: patch16(REC(0), AGX_CMD_COMPUTE); break;
        case AGX_SUBMIT_E_CMD_SIZE: patch16(REC(0) + 2, 100); break;
        case AGX_SUBMIT_E_BARRIER: patch16(REC(0) + 6, 3); break; /* a compute barrier: not allowed */
        case AGX_SUBMIT_E_RANGE: patch64(REC(0) + offsetof(agx_cmd_render, state) + offsetof(agx_va_range, va), U_TOP); patch32(REC(0) + offsetof(agx_cmd_render, state) + offsetof(agx_va_range, size), 0x100); break;
        case AGX_SUBMIT_E_ALIGN: patch64(REC(0) + offsetof(agx_cmd_render, shaders) + offsetof(agx_va_range, va), 0x10000118008ull); break;
        case AGX_SUBMIT_E_OVERLAP: patch64(REC(0) + offsetof(agx_cmd_render, shaders) + offsetof(agx_va_range, va), 0x10000080000ull); break;
        case AGX_SUBMIT_E_TARGET: patch32(REC(0) + offsetof(agx_cmd_render, color) + offsetof(agx_target_desc, width), 0); break;
        case AGX_SUBMIT_E_LOAD_ACTION: patch32(REC(0) + offsetof(agx_cmd_render, load_action), 7); break;
        case AGX_SUBMIT_E_SHADER_WINDOW: patch64(REC(0) + offsetof(agx_cmd_render, shaders) + offsetof(agx_va_range, va), 0x20000000000ull - 0x4000); break;
        case AGX_SUBMIT_E_LAYOUT: patch32(REC(0) + offsetof(agx_cmd_render, color) + offsetof(agx_target_desc, layout), 9); break;
        case AGX_SUBMIT_E_USER_ADDR: patch64(REC(0) + sizeof(agx_cmd_render) + 0x398, U_TOP + 0x1000); break;
        case AGX_SUBMIT_E_USER_STREAM: patch64(REC(0) + sizeof(agx_cmd_render), 0x18010); break;
        case AGX_SUBMIT_E_USER_ZERO: patch64(REC(0) + sizeof(agx_cmd_render) + 0x10, 1); break;       /* zero_u2: a must-be-zero word the core would turn into a knob */
        case AGX_SUBMIT_E_USER_ADDR_ZERO: patch64(REC(0) + sizeof(agx_cmd_render) + 0x60, 0); break;  /* ctxsw_state_va: non-zero in every captured scene */
        case AGX_SUBMIT_E_USER_VALUE: patch64(REC(0) + sizeof(agx_cmd_render) + 0x238, 0xdeadbeefdeadbeefull); break; /* a word of unknown meaning with a value no scene has */
        default: break;
        }
        log_reset();
        CHECK_EQ(agx_gpu_submit_render(&g, blob, blob_len, &l, 20, &r), AGX_EINVAL);
        if (r.vstatus != cases[i].want)
            printf("class %s: got %d (%s), want %d\n", cases[i].what, (int)r.vstatus, agx_submit_status_str(r.vstatus), (int)cases[i].want);
        CHECK_EQ(r.vstatus, cases[i].want);
        CHECK_EQ(r.why, AGX_SUBMIT_WHY_BLOB);
        CHECK_EQ(r.passes_done, 0);
        CHECK(strstr(logtext, "submit refused: blob") != NULL);
    }
    /* sizes the validator class E_SIZE covers: too short, not 8-aligned, above the context's maximum, and the null cases */
    blob_build(1);
    CHECK_EQ(agx_gpu_submit_render(&g, blob, 16, &l, 20, &r), AGX_EINVAL);
    CHECK_EQ(r.vstatus, AGX_SUBMIT_E_SIZE);
    CHECK_EQ(agx_gpu_submit_render(&g, blob, blob_len - 4, &l, 20, &r), AGX_EINVAL);
    CHECK_EQ(r.vstatus, AGX_SUBMIT_E_SIZE);
    l.max_total_size = (uint32_t)blob_len - 8;
    CHECK_EQ(agx_gpu_submit_render(&g, blob, blob_len, &l, 20, &r), AGX_EINVAL);
    CHECK_EQ(r.vstatus, AGX_SUBMIT_E_SIZE);
    l = limits();
    CHECK_EQ(agx_gpu_submit_render(&g, NULL, blob_len, &l, 20, &r), AGX_EINVAL);
    CHECK_EQ(r.vstatus, AGX_SUBMIT_E_NULL);
    CHECK_EQ(agx_gpu_submit_render(&g, blob, blob_len, NULL, 20, &r), AGX_EINVAL);
    CHECK_EQ(r.vstatus, AGX_SUBMIT_E_NULL);
    CHECK(g.rnd.ts[0] == ts0 && g.rnd.ts[1] == ts1 && g.rnd.job_n == j0); /* nothing was kicked */
    CHECK(!g.partial_latched);
}

TEST(submit_refuses_a_range_that_is_not_staged_and_a_target_that_is_not_the_staged_target) {
    struct agx_gpu_submit_res r;
    agx_submit_limits l = limits();
    uint64_t ts0;

    submit_ctx(0);
    ts0 = g.rnd.ts[0];
    /* the stream (and user word 0, which must equal it) at 0x20000: inside the user half, 16-aligned, in no staged segment */
    blob_build(1);
    patch64(REC(0) + offsetof(agx_cmd_render, vdm_stream) + offsetof(agx_va_range, va), 0x20000);
    patch64(REC(0) + sizeof(agx_cmd_render), 0x20000);
    CHECK_EQ(agx_gpu_submit_render(&g, blob, blob_len, &l, 20, &r), AGX_EINVAL);
    CHECK_EQ(r.vstatus, AGX_SUBMIT_OK);
    CHECK_EQ(r.why, AGX_SUBMIT_WHY_RANGE);
    CHECK_EQ(r.failed_pass, 0);
    CHECK(strstr(logtext, "not in the staged memory") != NULL);
    /* the shaders range runs past the end of the staged segment (0x4000 bytes at 2^40 + 0x118000) */
    blob_build(1);
    patch32(REC(0) + offsetof(agx_cmd_render, shaders) + offsetof(agx_va_range, size), 0x8000);
    CHECK_EQ(agx_gpu_submit_render(&g, blob, blob_len, &l, 20, &r), AGX_EINVAL);
    CHECK_EQ(r.why, AGX_SUBMIT_WHY_RANGE);
    /* a target in staged memory that is not the staged render target */
    blob_build(1);
    patch64(REC(0) + offsetof(agx_cmd_render, color) + offsetof(agx_target_desc, va), 0x10000118000ull);
    patch64(REC(0) + offsetof(agx_cmd_render, color) + offsetof(agx_target_desc, size_bytes), 0x4000);
    patch32(REC(0) + offsetof(agx_cmd_render, shaders) + offsetof(agx_va_range, size), 0);
    patch64(REC(0) + offsetof(agx_cmd_render, shaders) + offsetof(agx_va_range, va), 0);
    log_reset();
    CHECK_EQ(agx_gpu_submit_render(&g, blob, blob_len, &l, 20, &r), AGX_EINVAL);
    CHECK_EQ(r.why, AGX_SUBMIT_WHY_RANGE);
    CHECK(strstr(logtext, "render target of the staged context") != NULL);
    /* the descriptor of the record is smaller than the size the user block asks for (64 x 64 in the block, 32 x 32 in the record) */
    blob_build(1);
    patch64(REC(0) + offsetof(agx_cmd_render, color) + offsetof(agx_target_desc, size_bytes), 0x4000);
    patch32(REC(0) + offsetof(agx_cmd_render, color) + offsetof(agx_target_desc, pitch_bytes), 128);
    patch32(REC(0) + offsetof(agx_cmd_render, color) + offsetof(agx_target_desc, width), 32);
    patch32(REC(0) + offsetof(agx_cmd_render, color) + offsetof(agx_target_desc, height), 32);
    CHECK_EQ(agx_gpu_submit_render(&g, blob, blob_len, &l, 20, &r), AGX_EINVAL);
    CHECK_EQ(r.vstatus, AGX_SUBMIT_E_USER_VALUE);      /* agx-rtsize: the validator holds the size words of the block to the descriptor (any size is valid, a mismatch is not) before the core compares the knobs */
    CHECK_EQ(g.rnd.ts[0], ts0);
}

/* F3 of review 2: the render size, layers and samples of the user block must equal the descriptor of the record (one layer, one sample), in 64-bit arithmetic */
TEST(submit_refuses_a_user_block_whose_render_size_layers_or_samples_differ_from_the_target_descriptor) {
    struct agx_gpu_submit_res r;
    agx_submit_limits l = limits();
    uint64_t ts0;
    const size_t ub = REC(0) + sizeof(agx_cmd_render);

    submit_ctx(0);
    ts0 = g.rnd.ts[0];
    for (unsigned c = 0; c < 4; c++) {
        const size_t cd = REC(0) + offsetof(agx_cmd_render, color);

        blob_build(1);
        switch (c) {
        case 0: /* the descriptor says 32 x 32, the block 64 x 64 */
            patch32(cd + offsetof(agx_target_desc, width), 32); patch32(cd + offsetof(agx_target_desc, height), 32); patch32(cd + offsetof(agx_target_desc, pitch_bytes), 128);
            patch64(cd + offsetof(agx_target_desc, size_bytes), 0x4000);
            break;
        case 1: /* width only: 48 x 64 */
            patch32(cd + offsetof(agx_target_desc, width), 48); patch32(cd + offsetof(agx_target_desc, pitch_bytes), 192);
            break;
        case 2: patch64(ub + 0x898, 3); break;                  /* layers 3 (LAYERED4 R10: 4 and 8 are accepted as captured, with the layers knob equal to the word; no capture has 3, so the validator refuses it first) */
        case 3: /* samples 4 (0x6_0000_0004, captured) on a descriptor of one sample's size: MSKMD scales the size check by the samples, so the target is too small (the samples gate itself is gone, see mskmd_*) */
            patch64(ub + 0x848, 25769803780ull);
            patch64(cd + offsetof(agx_target_desc, size_bytes), 0x4000);
            break;
        }
        log_reset();
        CHECK_EQ(agx_gpu_submit_render(&g, blob, blob_len, &l, 20, &r), AGX_EINVAL);
        if (c < 3) {   /* agx-rtsize: a size the block and the descriptor disagree on is refused by the validator first (the core's knob comparison stays behind it for samples; layers 3 likewise since LAYERED4) */
            CHECK_EQ(r.vstatus, AGX_SUBMIT_E_USER_VALUE);
            CHECK_EQ(g.rnd.ts[0], ts0);
            continue;
        }
        CHECK_EQ(r.vstatus, AGX_SUBMIT_OK);
        if (c == 3) {
            CHECK_EQ(r.why, AGX_SUBMIT_WHY_RANGE);
            CHECK(strstr(logtext, "samples included") != NULL);
        } else {
            CHECK_EQ(r.why, AGX_SUBMIT_WHY_TARGET);
            CHECK(strstr(logtext, "target descriptor of the record") != NULL);
        }
        CHECK_EQ(g.rnd.ts[0], ts0); /* nothing was kicked */
    }
    /* W = H = 0x80000000: W * H * 4 = 2^64 wraps to 0 in 64-bit arithmetic (F3). Since F2 the validator refuses the value first (no captured scene has it); the core's own check (kv != descriptor)
     * is the second line and is exercised by the cases above */
    blob_build(1);
    patch32(ub + 0x498, 0x80000000u);
    patch32(ub + 0x49c, 0x80000000u);
    CHECK_EQ(agx_gpu_submit_render(&g, blob, blob_len, &l, 20, &r), AGX_EINVAL);
    CHECK_EQ(r.vstatus, AGX_SUBMIT_E_USER_VALUE);
    CHECK_EQ(g.rnd.ts[0], ts0);
    blob_build(1); /* the unchanged blob still runs */
    CHECK_EQ(agx_gpu_submit_render(&g, blob, blob_len, &l, 20, &r), AGX_OK);
}

/* F1 of review 2: every non-zero address word of the user block must name staged memory. 0x7204000000 is inside the user half [0, 2^41) the validator accepts, and is where the core's own
 * firmware-visible buffers of render range 6 live (TA / 3D records, kick queues, PM state, RTM): the GPU must never be pointed at them from a user block. */
TEST(submit_refuses_every_address_word_of_the_user_block_that_names_unstaged_memory) {
    static const uint16_t offs[] = { AGX_USER_ADDR_WORD_TABLE };
    struct agx_gpu_submit_res r;
    agx_submit_limits l = limits();
    uint64_t ts0;
    const size_t ub = REC(0) + sizeof(agx_cmd_render);
    unsigned n = 0;

    submit_ctx(0);
    ts0 = g.rnd.ts[0];
    for (unsigned i = 1; i < sizeof offs / sizeof offs[0]; i++) { /* word 0 is the stream: its range is checked with the record's */
        blob_build(1);
        patch64(ub + offs[i], 0x7204000000ull); /* e.g. depth_store_va / ctxsw_state_va at the 3D kick queue */
        log_reset();
        CHECK_EQ(agx_gpu_submit_render(&g, blob, blob_len, &l, 20, &r), AGX_EINVAL);
        CHECK_EQ(r.vstatus, AGX_SUBMIT_OK);
        CHECK_EQ(r.why, AGX_SUBMIT_WHY_RANGE);
        CHECK(strstr(logtext, "user block word") != NULL);
        CHECK_EQ(g.rnd.ts[0], ts0);
        n++;
    }
    CHECK_EQ(n, AGX_USER_ADDR_WORD_COUNT - 1);
    blob_build(1);
    CHECK_EQ(agx_gpu_submit_render(&g, blob, blob_len, &l, 20, &r), AGX_OK); /* the unchanged block runs */
    /* an optional word (depth_store_va, zero in some captured scene) may be zero, and a staged address is fine */
    blob_build(1);
    patch64(ub + 0x410, 0x18400);
    CHECK_EQ(agx_gpu_submit_render(&g, blob, blob_len, &l, 20, &r), AGX_OK);
}

/* every word that agx_rpl_mirror copies into the 3D record is covered by a check of the submit path: an address word (staged check), a must-be-zero word, or a word with a value
 * list. Found by tagging every 8-byte word of the user block's common record and seeing which land in the 3D record. */
TEST(every_user_block_word_mirrored_into_the_3d_record_is_covered_by_an_address_zero_or_value_list_check) {
    static const uint16_t addr[] = { AGX_USER_ADDR_WORD_TABLE }, zero[] = { AGX_USER_ZERO_WORD_TABLE }, seen[] = { AGX_USER_SEEN_OFF_TABLE };
    static uint8_t ub[AGX_USER_BLOCK_BYTES], r3d[0x2400];
    unsigned mirrored = 0, in_addr = 0;

    for (unsigned w = 0; w < AGX_USER_BLOCK_BYTES / 8; w++) {
        uint64_t tag = 0x7a6700000000ull | w;

        memcpy(ub + 8 * w, &tag, 8);
    }
    memset(r3d, 0, sizeof r3d);
    agx_rpl_mirror(ub, sizeof ub, r3d);
    for (unsigned o = 0; o + 8 <= sizeof r3d; o += 4) { /* one destination (+0x1f7c) is only 4-byte aligned */
        uint64_t v;
        unsigned off, k, hit = 0;

        memcpy(&v, r3d + o, 8);
        if ((v & 0xffffffff00000000ull) != 0x7a6700000000ull)
            continue;
        off = (unsigned)(v & 0xffffffffu) * 8;
        mirrored++;
        for (k = 0; k < sizeof addr / sizeof addr[0]; k++)
            if (addr[k] == off) { hit++; in_addr++; }
        for (k = 0; k < sizeof zero / sizeof zero[0]; k++)
            hit += zero[k] == off;
        for (k = 0; k < sizeof seen / sizeof seen[0]; k++)
            hit += seen[k] == off;
        hit += off == 0x3e0 || off == 0x498 || off == 0x840;      /* the three size words: held to the target descriptor by the validator (agx_submit_abi.c) */
        if (hit != 1)
            printf("user block word +0x%x mirrored to +0x%x is covered %u times\n", off, o, hit);
        CHECK_EQ(hit, 1);
    }
    CHECK(mirrored >= 41); /* the 41 words of the table in agx_render_replay.c (two destinations may share a source) */
    CHECK(in_addr >= 6);   /* background_args_va, scissor / depth-bias arrays, depth / stencil load, eot_a */
}

/* F1 of review 2: the bridge container of the host triangle (ub_tri0, tests/agxumd_host `make bridge`) goes through the WHOLE core check now: the validator with the zero policy and the
 * value lists, every address word staged, the target equal to the staged render target. The container is not in the repository: AGX_UB_TRI0 or the default path; absent = SKIP, visibly. */
TEST(the_bridge_container_ub_tri0_passes_the_full_core_check_and_every_address_word_is_staged) {
    static const uint16_t offs[] = { AGX_USER_ADDR_WORD_TABLE };
    const char *path = getenv("AGX_UB_TRI0") != NULL ? getenv("AGX_UB_TRI0") : "./scratch/agxkmd-night-build/bridge/ub_tri0.rpl";
    FILE *fp = fopen(path, "rb");
    static uint8_t img[0x100000 + 0x10000];
    size_t n;
    uint32_t flags, abi_off, abi_len;
    struct agx_gpu_submit_res r;
    agx_submit_limits l = limits();
    const uint8_t *user;
    unsigned nz = 0;

    if (fp == NULL) {
        printf("SKIP the_bridge_container_ub_tri0_passes_the_full_core_check (%s not readable; make -C tests/agxumd_host bridge BRIDGE_DIR=<dir>, then AGX_UB_TRI0=<dir>/ub_tri0.rpl)\n", path);
        return;
    }
    n = fread(img, 1, sizeof img, fp);
    fclose(fp);
    CHECK(n > 0x100 && n <= 0x100000);
    memcpy(&flags, img + 0x0c, 4); /* AGX_RPLF_FLAG_SUBMIT = bit 0, ABI blob at +0x2c / +0x30 (openboot/src/agx_rplfile.c agx_rplf_abi) */
    CHECK(flags & 1);
    memcpy(&abi_off, img + 0x2c, 4);
    memcpy(&abi_len, img + 0x30, 4);
    CHECK(abi_len == AGX_SUBMIT_SIZE(1) && abi_off + abi_len <= n);
    ensure_boot();
    CHECK(g.rnd.allocated);
    script = SCRIPT_SUBMIT;
    inject_s2_54 = inject_s1_70 = 0;
    submit_hang = rec_deaf = fault_once = rec_clears = 0;
    agx_rnd_cfg_reset(&g.rnd.cfg);
    g.partial_latched = 0;
    CHECK_EQ(agx_gpu_render_stage(&g, img, n, 1), AGX_OK);
    CHECK(g.rnd.rpl.on);
    log_reset();
    user = img + abi_off + sizeof(agx_submit_hdr) + sizeof(agx_cmd_render);
    for (unsigned i = 0; i < sizeof offs / sizeof offs[0]; i++) {
        uint64_t w;

        memcpy(&w, user + offs[i], 8);
        nz += w != 0;
    }
    CHECK(nz >= 11); /* the words zero is refused in are all there */
    CHECK_EQ(agx_submit_validate(img + abi_off, abi_len, &l), AGX_SUBMIT_OK);
    CHECK_EQ(agx_gpu_submit_render(&g, img + abi_off, abi_len, &l, 20, &r), AGX_OK);
    CHECK_EQ(r.why, AGX_SUBMIT_WHY_NONE);
    CHECK_EQ(r.passes_done, 1);
    CHECK(r.job.done);
    script = SCRIPT_NONE;
}

TEST(submit_without_a_staged_context_is_unresolved_residency) {
    struct agx_gpu_submit_res r;
    agx_submit_limits l = limits();

    submit_ctx(0);
    CHECK_EQ(agx_rnd_replay_off(&g.dev, &g.mm, &g.rnd), AGX_OK);
    blob_build(1);
    log_reset();
    CHECK_EQ(agx_gpu_submit_render(&g, blob, blob_len, &l, 20, &r), AGX_EUNRESOLVED);
    CHECK_EQ(r.why, AGX_SUBMIT_WHY_NO_CONTEXT);
    CHECK(strstr(logtext, "AGX UNRESOLVED(residency)") != NULL);
}

TEST(submit_never_allows_grow_mode_2) {
    struct agx_gpu_submit_res r;
    agx_submit_limits l = limits();
    uint64_t ts0;

    submit_ctx(2); /* the knob set by hand before the stage survives into the record (RPL_KEEP) */
    ts0 = g.rnd.ts[0];
    blob_build(1);
    CHECK_EQ(agx_gpu_submit_render(&g, blob, blob_len, &l, 20, &r), AGX_EPOLICY);
    CHECK_EQ(r.why, AGX_SUBMIT_WHY_GROW);
    CHECK(strstr(logtext, "GROW mode 2") != NULL);
    CHECK_EQ(g.rnd.ts[0], ts0);
    submit_ctx(1); /* mode 1 is allowed */
    CHECK_EQ(agx_gpu_submit_render(&g, blob, blob_len, &l, 20, &r), AGX_OK);
}

TEST(submit_is_refused_by_the_dvfs_guard_without_a_force_word_and_kicks_nothing) {
    struct agx_gpu_submit_res r;
    agx_submit_limits l = limits();
    uint64_t ts0;
    uint32_t j0;

    submit_ctx(0);
    script = SCRIPT_NONE;
    blob_build(1);
    ts0 = g.rnd.ts[0];
    j0 = g.rnd.job_n;
    unsafe_on();
    CHECK_EQ(agx_gpu_submit_render(&g, blob, blob_len, &l, 20, &r), AGX_EPOLICY);
    unsafe_off();
    CHECK_EQ(r.why, AGX_SUBMIT_WHY_GUARD);
    CHECK(r.guard.v != AGX_DVFS_OK && r.guard.note == AGX_GUARD_REFUSED);
    CHECK(strstr(logtext, "kick refused by the DVFS guard") != NULL);
    CHECK(g.rnd.ts[0] == ts0 && g.rnd.job_n == j0);
    CHECK(!g.partial_latched);
    script = SCRIPT_SUBMIT;
    CHECK_EQ(agx_gpu_submit_render(&g, blob, blob_len, &l, 20, &r), AGX_OK); /* the same blob goes once the state is safe again */
}

TEST(submit_latches_on_s2_54_alone_which_the_hardware_results_do_not_cover_and_refuses_every_later_submission) {
    struct agx_gpu_submit_res r;
    agx_submit_limits l = limits();
    uint64_t ts0;

    submit_ctx(0);
    recoveries = 0;
    inject_s2_54 = 3; /* S2+0x54 non-zero, S1+0x70 zero */
    blob_build(1);
    CHECK_EQ(agx_gpu_submit_render(&g, blob, blob_len, &l, 20, &r), AGX_OK); /* the job itself completed */
    CHECK(r.job.done && r.latched_now && g.partial_latched);
    CHECK_EQ(r.why, AGX_SUBMIT_WHY_PARTIAL);
    CHECK(r.s2_54 == 3 && r.s1_70 == 0 && r.recoveries == 0 && recoveries == 0);
    CHECK(strstr(logtext, "AGX UNRESOLVED(partial-state)") != NULL);
    /* the next one, whatever it is, is refused before a byte is validated or kicked */
    inject_s2_54 = 0;
    ts0 = g.rnd.ts[0];
    log_reset();
    CHECK_EQ(agx_gpu_submit_render(&g, blob, blob_len, &l, 20, &r), AGX_EPOLICY);
    CHECK_EQ(r.why, AGX_SUBMIT_WHY_LATCHED);
    CHECK(!r.latched_now);
    CHECK(strstr(logtext, "AGX UNRESOLVED(partial-state)") != NULL);
    CHECK_EQ(g.rnd.ts[0], ts0);
    CHECK_EQ(agx_gpu_submit_render(&g, NULL, 0, NULL, 20, &r), AGX_EPOLICY);
}

static void later_submission_is_refused(const agx_submit_limits *l);

/* P1: after a job whose S1+0x70 is non-zero the level-1 recovery runs, its success is checked, and only then the next pass / submission is accepted */
TEST(submit_recovers_after_a_partial_render_job_and_the_second_job_runs) {
    struct agx_gpu_submit_res r;
    agx_submit_limits l = limits();
    volatile uint32_t *st = (volatile uint32_t *)(agx_gpu_rec_blk(&g) + AGX_GPU_REC_ST);
    uint32_t j0, n0;

    submit_ctx(0);
    recoveries = 0;
    recover_cycles = 1;
    rec_clears = fw_stops = 1; /* the firmware's reset clears the counters, as on hardware */
    inject_s1_70 = 0x14;
    blob_build(1);
    j0 = g.rnd.job_n;
    n0 = g.partial_rec_n;
    CHECK_EQ(agx_gpu_submit_render(&g, blob, blob_len, &l, 20, &r), AGX_OK);
    CHECK_EQ(r.why, AGX_SUBMIT_WHY_NONE);
    CHECK(r.job.done && !r.latched_now && !g.partial_latched);
    CHECK_EQ(r.s1_70, 0x14);
    CHECK_EQ(r.partial_renders, 0x14);
    CHECK_EQ(r.recoveries, 1);
    CHECK_EQ(recoveries, 1); /* the firmware saw exactly one stop / ack handshake */
    CHECK_EQ(g.partial_rec_n, n0 + 1);
    CHECK_EQ(*st, 0); /* the handshake is back at 0 */
    CHECK(g.rnd.queues); /* level 1 keeps the queue registration */
    CHECK(strstr(logtext, "partial-render recovery: the job had 20 partial render(s) (S1 +0x70): recover level 1 COMPLETE (1 so far in this boot)") != NULL);
    CHECK(strstr(logtext, "AGX UNRESOLVED(partial-state)") == NULL);
    /* the second job of the boot is accepted and runs */
    log_reset();
    CHECK_EQ(agx_gpu_submit_render(&g, blob, blob_len, &l, 20, &r), AGX_OK);
    CHECK(r.job.done && r.recoveries == 0 && r.partial_renders == 0);
    CHECK_EQ(g.rnd.job_n, j0 + 2);
    CHECK_EQ(recoveries, 1);
}

/* merge with a feature branch: g->prec_obs (the monitor's automatic-recovery hooks) replaces the core's two lines on the submit path; NULL again = the core's lines */
static unsigned obs_before, obs_after, obs_n;
static int obs_rc;
static void obs_b(void *ctx) { (void)ctx; obs_before++; }
static void obs_a(void *ctx, uint32_t n, int rc) { (void)ctx; obs_after++; obs_n = n; obs_rc = rc; }

TEST(submit_passes_the_partial_recovery_through_the_observer_in_g_prec_obs) {
    struct agx_gpu_submit_res r;
    agx_submit_limits l = limits();
    const struct agx_gpu_prec_hooks ph = {NULL, NULL, obs_b, obs_a, NULL};

    submit_ctx(0);
    recoveries = 0;
    recover_cycles = 1;
    rec_clears = fw_stops = 1;
    inject_s1_70 = 0x14;
    blob_build(1);
    obs_before = obs_after = obs_n = 0;
    obs_rc = -9;
    g.prec_obs = &ph;
    CHECK_EQ(agx_gpu_submit_render(&g, blob, blob_len, &l, 20, &r), AGX_OK);
    g.prec_obs = NULL;
    CHECK_EQ(r.recoveries, 1);
    CHECK_EQ(recoveries, 1);
    CHECK(obs_before == 1 && obs_after == 1 && obs_n == 0x14 && obs_rc == 0);
    CHECK(strstr(logtext, "partial-render recovery: the job had 20 partial render(s)") == NULL); /* the observer printed instead of the core */
}

TEST(submit_recovers_between_the_passes_of_one_blob_and_also_when_s2_54_is_set_with_s1_70) {
    struct agx_gpu_submit_res r;
    agx_submit_limits l = limits();
    uint32_t j0;

    submit_ctx(0);
    recoveries = 0;
    rec_clears = fw_stops = 1;
    inject_s1_70 = 3;
    inject_s2_54 = 3;
    blob_build(2);
    j0 = g.rnd.job_n;
    CHECK_EQ(agx_gpu_submit_render(&g, blob, blob_len, &l, 20, &r), AGX_OK);
    CHECK_EQ(r.passes_done, 2); /* pass 1 started after the recovery of pass 0 */
    CHECK_EQ(g.rnd.job_n, j0 + 2);
    CHECK_EQ(recoveries, 1); /* the second pass found the counters cleared: no second recovery */
    CHECK_EQ(r.recoveries, 1);
    CHECK_EQ(r.partial_renders, 3);
    CHECK(!g.partial_latched);
}

TEST(submit_latches_when_the_recovery_after_partial_renders_does_not_complete) {
    struct agx_gpu_submit_res r;
    agx_submit_limits l = limits();
    uint64_t ts0;

    submit_ctx(0);
    inject_s1_70 = 1;
    rec_deaf = 1; /* the firmware never answers the stop */
    blob_build(2);
    CHECK_EQ(agx_gpu_submit_render(&g, blob, blob_len, &l, 20, &r), AGX_EIO);
    CHECK(r.job.done);
    CHECK_EQ(r.why, AGX_SUBMIT_WHY_PARTIAL_REC);
    CHECK_EQ(r.passes_done, 1);
    CHECK_EQ(r.recoveries, 0);
    CHECK(r.latched_now && g.partial_latched);
    CHECK(strstr(logtext, "recover level 1 FAILED") != NULL && strstr(logtext, "AGX UNRESOLVED(partial-state)") != NULL);
    ts0 = g.rnd.ts[0];
    inject_s1_70 = 0;
    later_submission_is_refused(&l);
    CHECK_EQ(g.rnd.ts[0], ts0);
}

TEST(submit_latches_when_the_recovery_is_due_but_the_handshake_state_is_not_zero) {
    struct agx_gpu_submit_res r;
    agx_submit_limits l = limits();
    volatile uint32_t *st = (volatile uint32_t *)(agx_gpu_rec_blk(&g) + AGX_GPU_REC_ST);

    submit_ctx(0);
    inject_s1_70 = 2;
    blob_build(1);
    *st = 1; /* the firmware stopped itself, no type-4 event counted: the tail runs no recovery, and the partial recovery refuses to send a stop */
    g.selfstop_off = 1; /* KMDLATCH: this test presets REC_ST at the entry to stand for a park during the job; K2 would latch it at the entry (see kmdlatch_k2_*) */
    recoveries = 0;
    CHECK_EQ(agx_gpu_submit_render(&g, blob, blob_len, &l, 20, &r), AGX_EIO);
    CHECK_EQ(r.why, AGX_SUBMIT_WHY_PARTIAL_REC);
    CHECK(strstr(logtext, "partial-render recovery NOT run") != NULL);
    CHECK(r.latched_now && g.partial_latched);
    CHECK_EQ(recoveries, 0);
    *st = 0;
    inject_s1_70 = 0;
}

TEST(light_render_runs_the_partial_render_recovery_after_the_job) {
    struct agx_gpu_light_render r;
    size_t n = rpl_synth();

    ensure_boot();
    script = SCRIPT_SUBMIT;
    submit_hang = rec_deaf = fault_once = 0;
    g.dev.rtkit->trace = 0;
    recoveries = 0;
    recover_cycles = 1;
    rec_clears = fw_stops = 1;
    inject_s2_54 = 0;
    inject_s1_70 = 9;
    g.partial_latched = 0;
    log_reset();
    CHECK_EQ(agx_gpu_light_render(&g, rpl_img, n, NULL, 0, 50, 20, &r), AGX_OK);
    CHECK(r.done);
    CHECK_EQ(r.partial_renders, 9);
    CHECK_EQ(r.partial_rec, AGX_PREC_DONE);
    CHECK_EQ(recoveries, 1);
    CHECK(strstr(logtext, "recover level 1 COMPLETE") != NULL);
    /* a failed one: AGX_EIO, and the later job is refused */
    inject_s1_70 = 9;
    rec_clears = 0;
    rec_deaf = 1;
    CHECK_EQ(agx_gpu_light_render(&g, rpl_img, n, NULL, 0, 51, 20, &r), AGX_EIO);
    CHECK_EQ(r.partial_rec, AGX_PREC_FAILED);
    CHECK(g.partial_latched);
    rec_deaf = 0;
    inject_s1_70 = 0;
    g.dev.rtkit->trace = 0;
    CHECK_EQ(agx_gpu_light_render(&g, rpl_img, n, NULL, 0, 52, 20, &r), AGX_EPOLICY);
    CHECK(strstr(logtext, "no render job runs until the next boot") != NULL);
    g.partial_latched = 0;
    script = SCRIPT_NONE;
    rec_clears = fw_stops = 0;
}

TEST(submit_stops_after_the_pass_that_latched_and_does_not_run_the_next_one) {
    struct agx_gpu_submit_res r;
    agx_submit_limits l = limits();
    uint32_t j0;

    submit_ctx(0);
    inject_s2_54 = 1;
    blob_build(2);
    j0 = g.rnd.job_n;
    CHECK_EQ(agx_gpu_submit_render(&g, blob, blob_len, &l, 20, &r), AGX_EPOLICY);
    CHECK_EQ(r.passes_done, 1);
    CHECK_EQ(r.failed_pass, 0);
    CHECK(r.latched_now && g.partial_latched);
    CHECK_EQ(g.rnd.job_n, j0 + 1);
}

/* F4 of review 2: a hang, a type-4 event and a failed recovery latch like a partial-render indicator, and every later submission is refused */
static void later_submission_is_refused(const agx_submit_limits *l)
{
    struct agx_gpu_submit_res r;
    uint64_t ts0 = g.rnd.ts[0];

    submit_hang = rec_deaf = fault_once = 0;
    log_reset();
    CHECK_EQ(agx_gpu_submit_render(&g, blob, blob_len, l, 20, &r), AGX_EPOLICY);
    CHECK_EQ(r.why, AGX_SUBMIT_WHY_LATCHED);
    CHECK_EQ(g.rnd.ts[0], ts0);
}

TEST(submit_latches_on_a_job_that_did_not_finish_and_refuses_the_next_one) {
    struct agx_gpu_submit_res r;
    agx_submit_limits l = limits();

    submit_ctx(0);
    blob_build(2);
    submit_hang = 1;
    CHECK_EQ(agx_gpu_submit_render(&g, blob, blob_len, &l, 20, &r), AGX_ETIMEDOUT);
    CHECK(r.job.sent && !r.job.done);
    CHECK_EQ(r.why, AGX_SUBMIT_WHY_HUNG);
    CHECK_EQ(r.passes_done, 0);
    CHECK(r.latched_now && g.partial_latched);
    CHECK(strstr(logtext, "did not finish") != NULL);
    later_submission_is_refused(&l);
}

/* SECRF F1: a firmware that crashed in an earlier ack gets nothing from the TDR recovery */
TEST(hang_recover_refuses_after_the_firmware_crashed_in_the_ack) {
    static struct agx_gpu cg; /* not the shared fixture g: zeroing g broke every later test of this file (UBSan trap in tdr_hung_job_..., review of SECRF) */
    struct agx_gpu_hang_res hr;

    memset(&cg, 0, sizeof cg);
    cg.ready = 1;
    cg.ksm_on = 1;
    cg.fw_crashed = 1;
    agx_gpu_hang_recover(&cg, NULL, &hr);
    CHECK(!hr.recovered && hr.why == AGX_HANG_FW_CRASHED && hr.rc == 0);
}

/* M2R: TDR. A scripted hung job, then the recovery the WDDM glue runs from DxgkDdiResetEngine / ResetFromTimeout (agx_gpu_hang_recover) */
TEST(tdr_hung_job_is_recovered_by_hang_recover_and_the_next_pass_runs) {
    struct agx_gpu_submit_res r;
    struct agx_gpu_hang_res h;
    agx_submit_limits l = limits();

    submit_ctx(0);
    blob_build(1);
    submit_hang = 1;
    CHECK_EQ(agx_gpu_submit_render(&g, blob, blob_len, &l, 20, &r), AGX_ETIMEDOUT);
    CHECK_EQ(r.why, AGX_SUBMIT_WHY_HUNG);
    CHECK(g.partial_latched && g.latch_hung); /* the latch is this hang's own */
    submit_hang = 0;
    fw_stops = 1; /* the firmware stops when the host's stop word is out (the hang case: state 0 -> 1 -> ack -> 3 -> 0) */
    recoveries = 0;
    recover_cycles = 1;
    g.fwr.restart_latched = 1; /* ICACHE.md 3b: a type-4 GPURestart was seen during the hang */
    agx_gpu_hang_recover(&g, NULL, &h);
    CHECK(h.recovered && h.latch_cleared && h.why == AGX_HANG_NONE && h.rc == 0);
    CHECK(!g.fwr.restart_latched); /* growth requests of later jobs are answered again */
    CHECK_EQ(recoveries, 1);
    CHECK(!g.partial_latched && !g.latch_hung);
    CHECK_EQ(g.rnd.queues, 0); /* level 2: the queue registration is dropped, the next submission sets it up again */
    CHECK(strstr(logtext, "hang recovery: level 2 COMPLETE") != NULL);
    fw_stops = 0;
    CHECK_EQ(agx_gpu_submit_render(&g, blob, blob_len, &l, 20, &r), AGX_OK); /* compute / render pass again after the recovery */
    CHECK_EQ(r.passes_done, 1);
    CHECK_EQ(agx_gpu_rec_u32(&g, AGX_GPU_REC_ST), 0); /* healthy: the handshake state is back to 0 */
}

/* FWREC.md (agx-int-110 report #6): two jobs complete, the third hangs, the host-requested recovery's walk covers exactly the hung kick of each queue because every doorbell
 * wrote the last submitted TS into the firmware's table (table 1 entry 6); with that table entry 0, as before the fix, the same walk runs into the never-written next entry
 * and the firmware crashes (no state 3, recovery NOT healthy) */
TEST(fwrec_host_recovery_walk_ends_at_the_last_submitted_kick_and_a_zero_table_crashes_the_firmware) {
    struct agx_gpu_submit_res r;
    struct agx_gpu_hang_res h;
    agx_submit_limits l = limits();
    uint32_t valid = 0;
    uint64_t ts = 0;
    uint8_t *e;

    submit_ctx(0);
    blob_build(1);
    for (unsigned i = 0; i < 2; i++) {
        CHECK_EQ(agx_gpu_submit_render(&g, blob, blob_len, &l, 20, &r), AGX_OK);
        CHECK(agx_ksm_lsub_get(&g.dev, knob_q(AGX_RK_Q_TA), &valid, &ts));
        CHECK_EQ(valid, 1);
        CHECK_EQ(ts, g.rnd.last_ta_ts); /* the TS of the kick entry the doorbell submitted */
        CHECK(agx_ksm_lsub_get(&g.dev, knob_q(AGX_RK_Q_3D), &valid, &ts));
        CHECK_EQ(valid, 1);
        CHECK_EQ(ts, g.rnd.last_3d_ts);
    }
    submit_hang = 1;
    CHECK_EQ(agx_gpu_submit_render(&g, blob, blob_len, &l, 20, &r), AGX_ETIMEDOUT);
    CHECK(g.rnd.last_ta_ts >= 2); /* the hung kick is not the queue's first: start > 0, the case that crashed on hardware */
    fw_walk_first[0] = g.rnd.last_ta_ts;
    fw_walk_first[1] = g.rnd.last_3d_ts;
    submit_hang = 0;
    fw_stops = fw_walks = 1;
    fw_crashed = 0;
    fw_walked = 0;
    recoveries = 0;
    recover_cycles = 1;
    agx_gpu_hang_recover(&g, NULL, &h);
    CHECK(h.recovered && h.rc == 0);
    CHECK(!fw_crashed);
    CHECK_EQ(fw_walked, 2); /* one pending kick per queue: the hung TA and its 3D */
    CHECK_EQ(agx_gpu_rec_u32(&g, AGX_GPU_REC_ST), 0);
    fw_walks = fw_stops = 0;
    CHECK_EQ(agx_gpu_submit_render(&g, blob, blob_len, &l, 20, &r), AGX_OK); /* the next job runs */

    /* the pre-fix table: the hung TA queue's entry left 0 */
    submit_hang = 1;
    CHECK_EQ(agx_gpu_submit_render(&g, blob, blob_len, &l, 20, &r), AGX_ETIMEDOUT);
    fw_walk_first[0] = g.rnd.last_ta_ts;
    fw_walk_first[1] = g.rnd.last_3d_ts;
    submit_hang = 0;
    e = (uint8_t *)g.fw.res[AGX_FWRES_T1].va + g.fw.t1_off[AGX_FWINIT_T1_LSUB] + (size_t)knob_q(AGX_RK_Q_TA) * AGX_FWINIT_LSUB_ENTRY;
    memset(e, 0, AGX_FWINIT_LSUB_ENTRY);
    fw_stops = fw_walks = 1;
    fw_crashed = 0;
    recoveries = 0;
    agx_gpu_hang_recover(&g, NULL, &h);
    CHECK(fw_crashed);
    CHECK(!h.recovered && h.rc == 1);
    CHECK_EQ(agx_gpu_rec_u32(&g, AGX_GPU_REC_ST), 2); /* report #6 of agx-int-110: state 2 after the host's ack */
    fw_walks = fw_stops = fw_crashed = 0;
    g.dev.rtkit->trace = 0;
    if (g.fw1.dev.rtkit != NULL)
        g.fw1.dev.rtkit->trace = 0;
    *(volatile uint32_t *)(agx_gpu_rec_blk(&g) + AGX_GPU_REC_ST) = 0; /* the later tests start from a healthy handshake */
    g.partial_latched = g.latch_hung = 0;
}

/* FWREC2.md Q1 (agx-int-112 p112h / p112k): after a COMPLETED host recovery of a 3D-stage hang the next job got no stamps. The model: the walk skips the hung 3D kick, the TA pass of
 * that job had completed (S1+0x14 = 1, S1+0x00 = 0 with 3D rec +0x2209 = 0), phase 2 does not resume the PB's paused TA queue. RecPbRelease 0 (the agx-int-112 driver): the
 * next job hangs; RecPbRelease 1: the host sets S1+0x00 = S1+0x14 before the ack, phase 2 resumes the queue and the next job runs */
static void pb_hang_then_recover(_Bool release, struct agx_gpu_hang_res *h)
{
    struct agx_gpu_submit_res r;
    agx_submit_limits l = limits();

    submit_ctx(0);
    blob_build(1);
    fw_pb_model = 1;
    fw_pb_paused = 0;
    CHECK_EQ(agx_gpu_submit_render(&g, blob, blob_len, &l, 20, &r), AGX_OK); /* a good job first: the hung one is not the queue's first */
    submit_hang = 1;
    CHECK_EQ(agx_gpu_submit_render(&g, blob, blob_len, &l, 20, &r), AGX_ETIMEDOUT);
    fw_walk_first[0] = g.rnd.last_ta_ts;
    fw_walk_first[1] = g.rnd.last_3d_ts;
    submit_hang = 0;
    fw_stops = fw_walks = 1;
    fw_crashed = 0;
    fw_walked = 0;
    recoveries = 0;
    recover_cycles = 1;
    g.rec_pb_release = release;
    log_reset();
    agx_gpu_hang_recover(&g, NULL, h);
    fw_walks = fw_stops = 0;
}

TEST(fwrec2_recovery_releases_the_pb_state_before_the_ack_and_the_next_job_runs) {
    struct agx_gpu_submit_res r;
    struct agx_gpu_hang_res h;
    agx_submit_limits l = limits();

    /* the agx-int-112 driver: the recovery completes, the firmware is healthy, the next job never stamps */
    pb_hang_then_recover(0, &h);
    CHECK(h.recovered && h.rc == 0);
    CHECK(fw_walked > 0);
    CHECK(fw_pb_paused);
    CHECK_EQ(agx_gpu_rec_u32(&g, AGX_GPU_REC_ST), 0);
    CHECK_EQ(agx_gpu_submit_render(&g, blob, blob_len, &l, 20, &r), AGX_ETIMEDOUT);
    CHECK_EQ(r.why, AGX_SUBMIT_WHY_HUNG);
    fw_pb_paused = 0; /* a fresh firmware for the second half */
    g.partial_latched = g.latch_hung = 0;
    /* RecPbRelease 1 */
    pb_hang_then_recover(1, &h);
    CHECK(h.recovered && h.rc == 0);
    CHECK(!fw_pb_paused);
    CHECK_EQ(g.rec_pb_released, 1);
    CHECK(strstr(logtext, "PB state of the active render instance released before the ack (S1+0x00 0 -> S1+0x14 1)") != NULL);
    CHECK_EQ(agx_gpu_submit_render(&g, blob, blob_len, &l, 20, &r), AGX_OK); /* the next job runs */
    /* with 3D rec +0x2209 = 0 every completed job leaves S1+0x14 ahead of S1+0x00 (the next recovery writes); once written the counters agree and a second call writes nothing */
    {
        uint32_t ta = 9, d3 = 9;

        (void)agx_rnd_pb_release(&g.dev, &g.rnd, &ta, &d3);
        CHECK_EQ(agx_rnd_pb_release(&g.dev, &g.rnd, &ta, &d3), 0);
        CHECK_EQ(ta, d3);
        CHECK_EQ(agx_rnd_pb_release(&g.dev, NULL, &ta, &d3), 0);
        CHECK_EQ(ta, 0);
    }
    fw_pb_model = 0;
    g.rec_pb_release = 0;
    g.partial_latched = g.latch_hung = 0;
}

TEST(tdr_hang_recover_fails_when_the_firmware_does_not_answer_and_the_latch_stays) {
    struct agx_gpu_submit_res r;
    struct agx_gpu_hang_res h;
    agx_submit_limits l = limits();

    submit_ctx(0);
    blob_build(1);
    submit_hang = 1;
    CHECK_EQ(agx_gpu_submit_render(&g, blob, blob_len, &l, 20, &r), AGX_ETIMEDOUT);
    rec_deaf = 1; /* no answer to the stop word */
    agx_gpu_hang_recover(&g, NULL, &h);
    CHECK(!h.recovered && !h.latch_cleared && h.why == AGX_HANG_RECOVER_FAILED && h.rc == 1);
    CHECK(g.partial_latched && g.latch_hung);
    CHECK(strstr(logtext, "NOT healthy") != NULL);
    g.dev.rtkit->trace = 0;
    if (g.fw1.dev.rtkit != NULL)
        g.fw1.dev.rtkit->trace = 0;
    submit_hang = rec_deaf = 0;
    later_submission_is_refused(&l);
}

/* TDRDISP: a fault latch (a type-4 event of a job, the firmware's own recovery ran) is cleared by a completed level-2 recovery like a hang latch (P188: it stayed until the next boot,
 * every submission of every process was refused, the panel froze); a latch of a not-understood partial-render state (S2+0x54 without S1+0x70) is cleared too (SECS2); SAPT is refused */
TEST(tdr_a_fault_latch_is_cleared_by_the_recovery_another_cause_is_not_and_sapt_is_refused) {
    struct agx_gpu_submit_res r;
    struct agx_gpu_hang_res h;
    agx_submit_limits l = limits();

    submit_ctx(0);
    blob_build(2);
    fault_once = 1; /* a type-4 event: latched by this fault alone */
    CHECK_EQ(agx_gpu_submit_render(&g, blob, blob_len, &l, 20, &r), AGX_EIO);
    CHECK(g.partial_latched && !g.latch_hung && g.latch_fault);
    fw_stops = 1;
    recoveries = 0;
    recover_cycles = 1;
    agx_gpu_hang_recover(&g, NULL, &h);
    CHECK(h.recovered && h.latch_cleared);
    CHECK(!g.partial_latched && !g.latch_fault);
    fw_stops = 0;
    CHECK_EQ(agx_gpu_submit_render(&g, blob, blob_len, &l, 20, &r), AGX_OK); /* the next submission runs (and registers the queues the recovery dropped) */

    inject_s2_54 = 5; /* S2+0x54 without S1+0x70: not understood, not a fault */
    CHECK(agx_gpu_submit_render(&g, blob, blob_len, &l, 20, &r) != AGX_OK); /* pass 0 latches, pass 1 is not run */
    inject_s2_54 = 0;
    CHECK(g.partial_latched && !g.latch_hung && !g.latch_fault && g.latch_pm); /* the S2-only kind */
    CHECK(agx_gpu_latch_worker_owned(&g));
    fw_stops = 1;
    agx_gpu_hang_recover(&g, NULL, &h);
    CHECK(h.recovered && h.latch_cleared); /* SECS2 (F3): every latch kind is cleared by a completed level-2 recovery (S2+0x54 alone used to stay for the boot) */
    CHECK(!g.partial_latched && !g.latch_pm);
    fw_stops = 0;
    g.dev.sapt_fatal = 1;
    agx_gpu_hang_recover(&g, NULL, &h);
    CHECK(!h.recovered && h.why == AGX_HANG_SAPT);
    g.dev.sapt_fatal = 0;
    g.partial_latched = g.latch_hung = g.latch_fault = g.latch_pm = 0;
    CHECK_EQ(agx_gpu_submit_render(&g, blob, blob_len, &l, 20, &r), AGX_OK); /* registers the queues again (the recovery dropped them): the next test starts as before */
}

/* SECS2 (F3): every latch kind has a flag, a completed level-2 recovery clears each one, a recovery that does not complete keeps it, and a hang / fault keeps its own kind alone */
TEST(secs2_each_latch_kind_is_cleared_by_a_completed_recovery_and_a_failed_one_keeps_it) {
    struct agx_gpu_submit_res r;
    struct agx_gpu_hang_res h;
    agx_submit_limits l = limits();

    submit_ctx(0);
    blob_build(2);
    inject_s2_54 = 5; /* kind pm: S2+0x54 without S1+0x70 */
    CHECK(agx_gpu_submit_render(&g, blob, blob_len, &l, 20, &r) != AGX_OK);
    inject_s2_54 = 0;
    CHECK(g.partial_latched && g.latch_pm && !g.latch_hung && !g.latch_fault && agx_gpu_latch_worker_owned(&g));
    CHECK_EQ(agx_gpu_submit_render(&g, blob, blob_len, &l, 20, &r), AGX_EPOLICY); /* refused while latched */
    rec_deaf = 1; /* the firmware does not answer the stop word: the recovery fails, the latch stays for the boot */
    agx_gpu_hang_recover(&g, NULL, &h);
    CHECK(!h.recovered && !h.latch_cleared && g.partial_latched && g.latch_pm);
    g.dev.rtkit->trace = 0;
    if (g.fw1.dev.rtkit != NULL)
        g.fw1.dev.rtkit->trace = 0;
    rec_deaf = 0;
    fw_stops = 1;
    recoveries = 0;
    recover_cycles = 1;
    agx_gpu_hang_recover(&g, NULL, &h);
    CHECK(h.recovered && h.latch_cleared && !g.partial_latched && !g.latch_pm && !agx_gpu_latch_worker_owned(&g));
    fw_stops = 0;
    CHECK_EQ(agx_gpu_submit_render(&g, blob, blob_len, &l, 20, &r), AGX_OK); /* the device runs again */
    /* a hang owns its kind alone (the TDR clears it, not the worker) */
    g.partial_latched = g.latch_hung = 1;
    g.latch_pm = 0;
    CHECK(!agx_gpu_latch_worker_owned(&g));
    g.partial_latched = g.latch_hung = g.latch_pm = g.latch_fault = 0;
    CHECK(!agx_gpu_latch_worker_owned(&g));
}

/* FAULTREC: a GPU page fault of the submitter's own user context that the firmware does not report (no type-4 event, no stamps; S3HW's P-UNMAP probes) used to be a hang: the stamp wait ran into
 * dxgkrnl's timeout and two TDRs followed. Attributed (a NEW valid MMU record, status bits 22:17 = the instance's CTX knob, CTX != 0) it is a fault latch: AGX_EIO, why FAULT, not HUNG (the glue
 * reports the fence, kills that process, and the worker's recovery clears the latch: no TDR). Anything else keeps the hang path. */
#define FR_STATUS(ctx) (1ull | 1ull << 4 | 17ull << 9 | (uint64_t)(ctx) << 17) /* valid, read, Page Invalid, requestor 17, context */

static void faultrec_job(uint64_t ctx_knob, uint64_t st, uint64_t aw)
{
    submit_ctx(0);
    blob_build(1);
    if (ctx_knob != 0)
        CHECK_EQ(agx_rnd_cfg_set(&g.rnd.rpl.cfg_pre, AGX_RK_CTX, ctx_knob), AGX_OK);
    submit_hang = 1; /* the job never stamps */
    inject_mmu_st = st;
    inject_mmu_aw = aw;
    inject_mmu_after = 2;
}

TEST(faultrec_an_attributed_user_fault_is_a_fault_latch_not_a_hang_and_the_recovery_clears_it) {
    struct agx_gpu_submit_res r;
    struct agx_gpu_hang_res h;
    agx_submit_limits l = limits();

    faultrec_job(1, FR_STATUS(1), 0x7220080140ull >> 6);
    CHECK_EQ(agx_gpu_submit_render(&g, blob, blob_len, &l, 20, &r), AGX_EIO);
    CHECK(r.job.sent && !r.job.done && r.job.user_fault && r.user_fault);
    CHECK_EQ(r.job.fault_ctx, 1u);
    CHECK_EQ(r.job.fault_va, 0x7220080140ull & ~0x3full);
    CHECK_EQ(r.why, AGX_SUBMIT_WHY_FAULT);
    CHECK(r.job.steps < 100u); /* returned at once, not after the whole wait (20 ms = 200 steps here; 3 s on the machine, past dxgkrnl's 2 s) */
    CHECK(g.partial_latched && g.latch_fault && !g.latch_hung && !g.latch_pm);
    CHECK(agx_gpu_latch_worker_owned(&g)); /* the worker recovers it between requests, dxgkrnl is never asked */
    CHECK(strstr(logtext, "FAULTREC") != NULL);
    submit_hang = 0;
    inject_mmu_st = 0;
    g.rnd.rpl.cfg_pre.set[AGX_RK_CTX] = g.rnd.cfg.set[AGX_RK_CTX] = 0; /* the device's own instance again */
    fw_stops = 1;
    recoveries = 0;
    recover_cycles = 1;
    agx_gpu_hang_recover(&g, NULL, &h);
    CHECK(h.recovered && h.latch_cleared && !g.partial_latched);
    fw_stops = 0;
    fake_os_set64(&f, GFX + AGX_GFX_OFF_MMU_FAULT_STAT, 0);
    CHECK_EQ(agx_gpu_submit_render(&g, blob, blob_len, &l, 20, &r), AGX_OK); /* the device runs again */
    CHECK(!r.user_fault);
}

TEST(faultrec_an_unattributed_fault_keeps_the_hang_path) {
    struct agx_gpu_submit_res r;
    agx_submit_limits l = limits();

    /* no CTX knob (the device's own instance, context 0) */
    faultrec_job(0, FR_STATUS(1), 0x1000);
    CHECK_EQ(agx_gpu_submit_render(&g, blob, blob_len, &l, 20, &r), AGX_ETIMEDOUT);
    CHECK_EQ(r.why, AGX_SUBMIT_WHY_HUNG);
    CHECK(!r.user_fault && !r.job.user_fault && g.latch_hung && !g.latch_fault);
    /* the record names another context than the instance's own */
    faultrec_job(2, FR_STATUS(1), 0x1000);
    CHECK_EQ(agx_gpu_submit_render(&g, blob, blob_len, &l, 20, &r), AGX_ETIMEDOUT);
    CHECK_EQ(r.why, AGX_SUBMIT_WHY_HUNG);
    CHECK(!r.user_fault && g.latch_hung && !g.latch_fault);
    /* context 0 in the record (kernel half) */
    faultrec_job(1, FR_STATUS(0), 0x1000);
    CHECK_EQ(agx_gpu_submit_render(&g, blob, blob_len, &l, 20, &r), AGX_ETIMEDOUT);
    CHECK_EQ(r.why, AGX_SUBMIT_WHY_HUNG);
    CHECK(!r.user_fault && g.latch_hung);
    /* no record at all: a plain hang */
    faultrec_job(1, 0, 0);
    CHECK_EQ(agx_gpu_submit_render(&g, blob, blob_len, &l, 20, &r), AGX_ETIMEDOUT);
    CHECK_EQ(r.why, AGX_SUBMIT_WHY_HUNG);
    CHECK(!r.user_fault && g.latch_hung);
}

TEST(faultrec_a_stale_record_from_before_the_kick_is_not_this_jobs_fault) {
    struct agx_gpu_submit_res r;
    agx_submit_limits l = limits();

    faultrec_job(1, 0, 0);
    fake_os_set64(&f, GFX + AGX_GFX_OFF_MMU_FAULT_STAT, FR_STATUS(1)); /* an earlier fault's record, still latched at the kick */
    fake_os_set64(&f, GFX + AGX_GFX_OFF_MMU_FAULT_ADDR, 0x1000);
    CHECK_EQ(agx_gpu_submit_render(&g, blob, blob_len, &l, 20, &r), AGX_ETIMEDOUT);
    CHECK_EQ(r.why, AGX_SUBMIT_WHY_HUNG);
    CHECK(!r.user_fault && g.latch_hung && !g.latch_fault);
}


/* FAULTREC2: P200's P-UNMAP probe (SEC, 2026-11-28) found the record in bank d800 = 2 (src 8, requestor 1, ctx 2), S3HW's in bank 7 (src 0x1c, requestor 17, ctx 1); FAULTREC's plain read of d8c0 sees
 * only the bank d800 names (here 0) and missed it, so the job ran into dxgkrnl's timeout (2 TDRs). A banked model of d8c0 / d8c8 (what a read returns depends on d800, like the hardware) and the two real records. */
static uint64_t fr2_bank_st[64], fr2_bank_aw[64];

static void fr2_bank_read(struct fake_os *fo, uint64_t addr)
{
    if (addr == GFX + AGX_GFX_OFF_MMU_FAULT_STAT || addr == GFX + AGX_GFX_OFF_MMU_FAULT_ADDR) {
        const uint64_t sel = fake_os_get64(fo, GFX + AGX_GFX_OFF_MMU_FAULT_SEL);
        const unsigned i = (unsigned)((sel & 15u) | ((sel >> 18) & 3u) << 4);

        fake_os_set64(fo, addr, addr == GFX + AGX_GFX_OFF_MMU_FAULT_STAT ? fr2_bank_st[i] : fr2_bank_aw[i]);
    }
}

#define FR2_P200_ST 0x80a6840211ull /* d800 0x2: Page Invalid read, requestor 1, ctx 2, va 0x7224080040 */
#define FR2_P200_AW 0x1c8902001ull
#define FR2_S3HW_ST 0x8066822211ull /* d800 0x7: Page Invalid read, requestor 17, ctx 1, va 0x7220080140 */
#define FR2_S3HW_AW 0x1c8802005ull

static void fr2_begin(uint64_t ctx_knob)
{
    for (unsigned i = 0; i < 64; i++)
        fr2_bank_st[i] = fr2_bank_aw[i] = 0;
    faultrec_job(ctx_knob, 0, 0);
    if (ctx_knob == 0)
        g.rnd.rpl.cfg_pre.set[AGX_RK_CTX] = g.rnd.cfg.set[AGX_RK_CTX] = 0; /* the device's own instance */
    fake_os_set64(&f, GFX + AGX_GFX_OFF_MMU_FAULT_SEL, 0x5); /* the firmware's own last selector: must be put back */
    f.on_read = fr2_bank_read;
}

static void fr2_end(void)
{
    f.on_read = NULL;
    submit_hang = 0;
    g.user_fault_off = 0;
    g.fscan_off = 0;
    for (unsigned i = 0; i < AGX_FSCAN_SEL; i++)
        g.fscan_st[i] = g.fscan_aw[i] = 0;
}

TEST(faultrec2_the_p200_record_in_bank_2_ends_the_wait_as_a_fault_and_d800_is_put_back) {
    struct agx_gpu_submit_res r;
    struct agx_gpu_hang_res h;
    agx_submit_limits l = limits();

    fr2_begin(2);
    fr2_bank_st[2] = FR2_P200_ST;
    fr2_bank_aw[2] = FR2_P200_AW;
    CHECK_EQ(agx_gpu_submit_render(&g, blob, blob_len, &l, 100, &r), AGX_EIO);
    CHECK(r.job.sent && !r.job.done && r.job.user_fault && r.user_fault);
    CHECK_EQ(r.job.fault_ctx, 2u);
    CHECK_EQ(r.job.fault_va, 0x7224080040ull & ~0x3full);
    CHECK_EQ(r.why, AGX_SUBMIT_WHY_FAULT);
    CHECK(r.job.steps < 1000u); /* ended at the first scan (step 500), not after the whole 3 s wait */
    CHECK(g.partial_latched && g.latch_fault && !g.latch_hung);
    CHECK_EQ(g.fscan_hits, 1u);
    CHECK_EQ(fake_os_get64(&f, GFX + AGX_GFX_OFF_MMU_FAULT_SEL), 0x5ull); /* the selector is put back */
    fr2_end();
    inject_mmu_st = 0;
    g.rnd.rpl.cfg_pre.set[AGX_RK_CTX] = g.rnd.cfg.set[AGX_RK_CTX] = 0;
    fw_stops = 1;
    recoveries = 0;
    recover_cycles = 1;
    agx_gpu_hang_recover(&g, NULL, &h);
    CHECK(h.recovered && h.latch_cleared && !g.partial_latched);
    for (unsigned i = 0; i < AGX_FSCAN_SEL; i++) /* the reset cleared the records: nothing is "already seen" */
        CHECK(g.fscan_st[i] == 0 && g.fscan_aw[i] == 0);
    fw_stops = 0;
    fake_os_set64(&f, GFX + AGX_GFX_OFF_MMU_FAULT_STAT, 0);
    CHECK_EQ(agx_gpu_submit_render(&g, blob, blob_len, &l, 20, &r), AGX_OK);
    CHECK(!r.user_fault);
}

TEST(faultrec2_the_s3hw_record_in_bank_7_with_ctx_1_is_found_the_same_way) {
    struct agx_gpu_submit_res r;
    agx_submit_limits l = limits();

    fr2_begin(1);
    fr2_bank_st[7] = FR2_S3HW_ST;
    fr2_bank_aw[7] = FR2_S3HW_AW;
    CHECK_EQ(agx_gpu_submit_render(&g, blob, blob_len, &l, 100, &r), AGX_EIO);
    CHECK(r.user_fault && r.job.user_fault);
    CHECK_EQ(r.job.fault_ctx, 1u);
    CHECK_EQ(r.job.fault_va, 0x7220080140ull & ~0x3full);
    CHECK_EQ(r.why, AGX_SUBMIT_WHY_FAULT);
    CHECK(g.latch_fault && !g.latch_hung);
    /* a sub-selector bank too (d800 = bank | sub << 18) and another context's valid record in a lower bank: only ours counts */
    fr2_end();
    g.latch_fault = g.partial_latched = 0;
    fr2_begin(1);
    fr2_bank_st[3] = FR2_P200_ST; /* ctx 2: not this instance's */
    fr2_bank_aw[3] = FR2_P200_AW;
    fr2_bank_st[0x20 | 9] = FR2_S3HW_ST;
    fr2_bank_aw[0x20 | 9] = FR2_S3HW_AW;
    CHECK_EQ(agx_gpu_submit_render(&g, blob, blob_len, &l, 100, &r), AGX_EIO);
    CHECK(r.user_fault);
    CHECK_EQ(r.job.fault_ctx, 1u);
    fr2_end();
}

TEST(faultrec2_what_it_cannot_attribute_keeps_the_hang_path) {
    struct agx_gpu_submit_res r;
    agx_submit_limits l = limits();
    uint32_t scans0;

    /* the record names another context (ctx 2 in the record, instance ctx 1) */
    fr2_begin(1);
    fr2_bank_st[2] = FR2_P200_ST;
    fr2_bank_aw[2] = FR2_P200_AW;
    CHECK_EQ(agx_gpu_submit_render(&g, blob, blob_len, &l, 100, &r), AGX_ETIMEDOUT);
    CHECK_EQ(r.why, AGX_SUBMIT_WHY_HUNG);
    CHECK(!r.user_fault && g.latch_hung && !g.latch_fault);
    fr2_end();
    /* the record is the right one but it was already looked at (a record from before this job) */
    g.latch_hung = g.partial_latched = 0;
    fr2_begin(2);
    fr2_bank_st[2] = FR2_P200_ST;
    fr2_bank_aw[2] = FR2_P200_AW;
    g.fscan_st[2] = FR2_P200_ST;
    g.fscan_aw[2] = FR2_P200_AW;
    CHECK_EQ(agx_gpu_submit_render(&g, blob, blob_len, &l, 100, &r), AGX_ETIMEDOUT);
    CHECK(!r.user_fault && g.latch_hung);
    fr2_end();
    /* dwm.exe (or no process): the glue sets user_fault_off, the old path decides */
    g.latch_hung = g.partial_latched = 0;
    fr2_begin(2);
    fr2_bank_st[2] = FR2_P200_ST;
    fr2_bank_aw[2] = FR2_P200_AW;
    g.user_fault_off = 1;
    scans0 = g.fscan_scans;
    CHECK_EQ(agx_gpu_submit_render(&g, blob, blob_len, &l, 100, &r), AGX_ETIMEDOUT);
    CHECK(!r.user_fault && g.latch_hung && g.fscan_scans == scans0);
    fr2_end();
    /* FaultScanOff 1: no scan */
    g.latch_hung = g.partial_latched = 0;
    fr2_begin(2);
    fr2_bank_st[2] = FR2_P200_ST;
    fr2_bank_aw[2] = FR2_P200_AW;
    g.fscan_off = 1;
    CHECK_EQ(agx_gpu_submit_render(&g, blob, blob_len, &l, 100, &r), AGX_ETIMEDOUT);
    CHECK(!r.user_fault && g.latch_hung);
    fr2_end();
    /* the device's own instance (no CTX knob) and context 0 in the record */
    g.latch_hung = g.partial_latched = 0;
    fr2_begin(0);
    fr2_bank_st[2] = FR2_P200_ST;
    fr2_bank_aw[2] = FR2_P200_AW;
    CHECK_EQ(agx_gpu_submit_render(&g, blob, blob_len, &l, 100, &r), AGX_ETIMEDOUT);
    CHECK(!r.user_fault && g.latch_hung);
    fr2_end();
}

TEST(faultrec2_a_job_that_stamps_in_time_never_scans) {
    struct agx_gpu_submit_res r;
    agx_submit_limits l = limits();
    const uint32_t scans0 = g.fscan_scans;

    submit_ctx(0);
    blob_build(1);
    submit_hang = 0;
    CHECK_EQ(agx_gpu_submit_render(&g, blob, blob_len, &l, 100, &r), AGX_OK);
    CHECK_EQ(g.fscan_scans, scans0);
}

TEST(faultrec2_the_glue_sets_the_dwm_exemption_and_the_registry_switch_is_wired) {
    FILE *fp = fopen(AGX_CORE_DIR "/../wddm/agx_wddm.c", "rb");
    static char src[4u << 20];
    size_t n = fp ? fread(src, 1, sizeof src - 1, fp) : 0;
    const char *set, *run;

    if (fp)
        fclose(fp);
    src[n] = 0;
    CHECK(n > 0);
    set = strstr(src, "a->g.user_fault_off = (c->proc == NULL || _stricmp(c->proc->img, \"dwm.exe\") == 0) ? 1 : 0;");
    run = strstr(src, "st = agx_gpu_submit_render_proc(&a->g, c->rc,");
    CHECK(set != NULL && run != NULL && set < run);
    CHECK(strstr(src, "a->g.fscan_off = a->prm.fault_scan_off != 0;") != NULL);
}


/* ---- FAULTREC3 (FAULTREC3-DESIGN.md): the P-UNMAP probe is a COMPUTE job; its wait must end on the firmware's own fault stop ----
 * The P201 timeline (pms-x-post.txt, 02:57Z): kick at ~23253.579, the type-4 (0x4c) and the self stop (REC_ST 1, kind 3, select_src 0x8) somewhere inside the 3 s wait, the record in bank 2
 * (status 0x80a6840211, addr word 0x1c8902001: Page Invalid read, requestor 1, ctx 2, va 0x7224080040) still latched 3 s after the kick, the wait ended at 3011 ms. The model below plays that: a
 * hook on the scripted firmware's delay raises a type-4 event and the self stop `fr3_at` delays after the kick (or never), with the banked record of fr2_bank_read. */
static unsigned fr3_n, fr3_at;
static _Bool fr3_stop, fr3_any, fr3_fired;
static void (*fr3_prev)(fake_os *);
static void (*fr3_prev_read)(struct fake_os *, uint64_t);
static _Bool fr3_prev_clock;

static void fr3_udelay(fake_os *fo)
{
    if (fr3_prev)
        fr3_prev(fo);
    if (fr3_at == 0 || fr3_fired || !(fr3_any || g.cw.armed))
        return;
    f.clock_ticks += 24000u; /* 1 ms per delay */
    if (++fr3_n < fr3_at)
        return;
    fr3_fired = 1;
    g.fwr.faults++;
    g.fwr.t4_ticks = f.clock_ticks;
    if (fr3_stop) {
        uint8_t *blk = (uint8_t *)agx_gpu_rec_blk(&g);

        ((volatile uint32_t *)(blk + AGX_GPU_REC_CNT))[0] = (uint32_t)agx_gpu_rec_cnt(&g) + 1; /* the firmware counts the recovery it starts */
        *(volatile uint32_t *)(blk + AGX_E730_RCV_KIND) = 3;
        *(volatile uint64_t *)(blk + AGX_E730_RCV_SELECT) = 8;
        *(volatile uint32_t *)(blk + AGX_GPU_REC_ST) = 1;
    }
}

static void fr3_end(void)
{
    fw_udelay = fr3_prev;
    f.on_read = fr3_prev_read;
    f.clock_on = fr3_prev_clock;
    fr3_at = 0;
    g.fr3_off = 0;
    g.user_fault_off = 0;
    g.partial_latched = g.latch_hung = g.latch_fault = g.latch_pm = 0;
    *(volatile uint32_t *)(agx_gpu_rec_blk(&g) + AGX_GPU_REC_ST) = 0;
    script = SCRIPT_NONE;
}

TEST(faultrec3_a_render_wait_ends_on_the_type4_and_self_stop_and_is_a_fault_latch_not_a_hang) {
    struct agx_gpu_submit_res r;
    agx_submit_limits l = limits();

    submit_ctx(0);
    blob_build(1);
    CHECK_EQ(agx_rnd_cfg_set(&g.rnd.rpl.cfg_pre, AGX_RK_CTX, 2), AGX_OK);
    submit_hang = 1; /* the job never stamps */
    script = SCRIPT_SUBMIT;
    for (unsigned i = 0; i < 64; i++)
        fr2_bank_st[i] = fr2_bank_aw[i] = 0;
    fr3_prev_read = f.on_read;
    fr3_prev_clock = f.clock_on;
    f.on_read = fr2_bank_read;
    f.clock_on = 1;
    fr3_n = 0;
    fr3_at = 4;
    fr3_stop = 1;
    fr3_any = 1;
    fr3_fired = 0;
    fr3_prev = fw_udelay;
    fw_udelay = fr3_udelay;
    g.fr3_off = 0;
    CHECK_EQ(agx_gpu_submit_render(&g, blob, blob_len, &l, 100, &r), AGX_EIO);
    CHECK(fr3_fired && r.job.sent && !r.job.done && r.job.fault_stop);
    CHECK_EQ(r.why, AGX_SUBMIT_WHY_FAULT);
    CHECK(r.job.steps < 500u); /* the 100 ms budget is 1000 steps of 100 us */
    CHECK(g.partial_latched && g.latch_fault && !g.latch_hung && !g.latch_pm);
    CHECK(strstr(logtext, "agx: RWAIT: slot ") != NULL && strstr(logtext, "end=fault-stop") != NULL);
    submit_hang = 0;
    g.rnd.rpl.cfg_pre.set[AGX_RK_CTX] = g.rnd.cfg.set[AGX_RK_CTX] = 0;
    fr3_end();
    fake_os_set64(&f, GFX + AGX_GFX_OFF_MMU_FAULT_STAT, 0); /* the bank model wrote the last bank it served */
    fake_os_set64(&f, GFX + AGX_GFX_OFF_MMU_FAULT_ADDR, 0);
    fake_os_set64(&f, GFX + AGX_GFX_OFF_MMU_FAULT_SEL, 0);
    for (unsigned i = 0; i < AGX_FSCAN_SEL; i++)
        g.fscan_st[i] = g.fscan_aw[i] = 0;
    script = SCRIPT_SUBMIT;
    fw_stops = 1; /* the worker's recovery of the fault latch, as the faultrec tests do */
    recoveries = 0;
    recover_cycles = 1;
    {
        struct agx_gpu_hang_res h;

        agx_gpu_hang_recover(&g, NULL, &h);
        CHECK(h.recovered);
    }
    fw_stops = 0;
    CHECK_EQ(agx_gpu_submit_render(&g, blob, blob_len, &l, 20, &r), AGX_OK); /* the device runs again (the recovery dropped the registration; this job registers it) */
    CHECK(!r.user_fault);
}

TEST(submit_latches_on_a_new_type_4_event_and_returns_an_error) {
    struct agx_gpu_submit_res r;
    agx_submit_limits l = limits();

    submit_ctx(0);
    blob_build(2);
    fault_once = 1; /* counted while the job runs; the firmware state stays 0, so no recovery runs */
    CHECK_EQ(agx_gpu_submit_render(&g, blob, blob_len, &l, 20, &r), AGX_EIO);
    CHECK(r.job.done);
    CHECK_EQ(r.job.new_faults, 1);
    CHECK_EQ(r.job.rec_after, -1);
    CHECK_EQ(r.why, AGX_SUBMIT_WHY_FAULT);
    CHECK_EQ(r.passes_done, 1);
    CHECK(r.latched_now && g.partial_latched);
    later_submission_is_refused(&l);
}

TEST(submit_latches_when_the_recovery_after_a_type_4_event_does_not_complete) {
    struct agx_gpu_submit_res r;
    agx_submit_limits l = limits();
    volatile uint32_t *st = (volatile uint32_t *)(agx_gpu_rec_blk(&g) + AGX_GPU_REC_ST);

    submit_ctx(0);
    blob_build(1);
    *st = 1; /* the firmware stopped itself (#1121) */
    g.selfstop_off = 1; /* KMDLATCH: this test presets REC_ST at the entry to stand for a park during the job; K2 would latch it at the entry (see kmdlatch_k2_*) */
    ((volatile uint32_t *)(agx_gpu_rec_blk(&g) + AGX_GPU_REC_CNT))[0] = 1 + (uint32_t)g.rec_n;
    fault_once = 1;
    rec_deaf = 1; /* and never answers the host's ack */
    CHECK_EQ(agx_gpu_submit_render(&g, blob, blob_len, &l, 20, &r), AGX_EIO);
    CHECK(r.job.rec_after > 0);
    CHECK_EQ(r.why, AGX_SUBMIT_WHY_RECOVERY);
    CHECK(r.latched_now && g.partial_latched);
    later_submission_is_refused(&l);
    *st = 0;
}

TEST(submit_reads_the_partial_render_indicators_before_the_type_4_recovery_that_clears_them) {
    struct agx_gpu_submit_res r;
    agx_submit_limits l = limits();
    volatile uint32_t *st = (volatile uint32_t *)(agx_gpu_rec_blk(&g) + AGX_GPU_REC_ST);

    submit_ctx(0);
    blob_build(1);
    inject_s2_54 = 5; /* the job left the indicator, then a type-4 event with the self-stop; the recovery of the tail runs and clears it */
    *st = 1;
    g.selfstop_off = 1; /* KMDLATCH: REC_ST is preset at the entry here to stand for a park during the job; K2 would latch it at the entry (see kmdlatch_k2_*) */
    ((volatile uint32_t *)(agx_gpu_rec_blk(&g) + AGX_GPU_REC_CNT))[0] = 1 + (uint32_t)g.rec_n;
    fault_once = 1;
    rec_clears = 1;
    CHECK_EQ(agx_gpu_submit_render(&g, blob, blob_len, &l, 20, &r), AGX_EIO);
    CHECK_EQ(r.job.rec_after, 0); /* the recovery completed */
    CHECK_EQ(*(volatile uint32_t *)((uint8_t *)g.rnd.b[AGX_RB_PMS].va + AGX_RND_PM_S2 + 0x54), 0); /* and cleared the word */
    CHECK_EQ(r.s2_54, 5); /* but the indicator was read before it */
    CHECK_EQ(r.why, AGX_SUBMIT_WHY_PARTIAL);
    CHECK(r.latched_now && g.partial_latched);
    CHECK(strstr(logtext, "S2+0x54 is set but S1+0x70 is not") != NULL);
    rec_clears = 0;
    /* the recovery dropped the queue registration (level 2): register it again now, so that the next test's event is counted during its own job and not during the registration */
    inject_s2_54 = 0;
    g.partial_latched = 0;
    CHECK_EQ(agx_gpu_submit_render(&g, blob, blob_len, &l, 20, &r), AGX_OK);
    CHECK(g.rnd.queues);
}

TEST(submit_latches_when_an_event_6_ends_without_a_block) {
    struct agx_gpu_submit_res r;
    agx_submit_limits l = limits();
    agx_submit_limits l0 = limits();
    struct agx_chan_ring *dc;

    submit_ctx(1); /* GROW 1: the event is answered; no PM block is left to list (exposed 0, the knobs already list them all) */
    g.rnd.exposed = 0;
    dc = &g.chans.ring[AGX_CHAN_RING_DEVCTL(0)];
    blob_build(1);
    ev6_during_job = 1;
    CHECK_EQ(agx_gpu_submit_render(&g, blob, blob_len, &l, 20, &r), AGX_EIO); /* a refused growth is an error: the picture is wrong */
    CHECK(dc->hdr->write != 0);
    CHECK(r.latched_now && g.partial_latched && r.grow_refused);
    CHECK_EQ(r.why, AGX_SUBMIT_WHY_GROW_REFUSED);
    CHECK(strstr(logtext, "growth request was refused") != NULL && strstr(logtext, "AGX UNRESOLVED(partial-state)") != NULL);
    CHECK_EQ(agx_gpu_submit_render(&g, blob, blob_len, &l0, 20, &r), AGX_EPOLICY);
    script = SCRIPT_NONE;
    g.partial_latched = 0;
    CHECK(g.rnd.grow_fallback); /* the instance falls back to growth off after a refused request */
    g.rnd.grow_fallback = 0;
}

/* ---- the driver's render-heap policy (agx_gpu_render_policy_driver): partial renders avoided first, the level-1 recovery only when one happened anyway ---- */

TEST(the_driver_render_policy_values_are_pinned_with_their_hardware_source_and_their_memory_cost) {
    const struct agx_gpu_render_policy p = agx_gpu_render_policy_driver();
    struct agx_rnd_cfg c;

    /* the task notes "Closing the partial render" (4358cd56): pc-E3 knob 0x3001 (= PM_BLOCKS) 96 runs set 343 without partial renders; pc-E4 GROW 1, TA_PMFLAG 1, PM_BLOCKS 96, PM_EXPOSE 4 answers
     * the growth requests of set 78 with blocks of the heap; the 64 listed + 32 pool split is AGX UNRESOLVED(heap-split) (not a hardware point) */
    CHECK_EQ(p.heap_blocks, 96u);
    CHECK_EQ(p.listed_blocks, 64u);
    CHECK_EQ(p.grow, 1u);
    CHECK_EQ(p.ta_pmflag, 1u);
    CHECK(AGX_RK_PM_BLOCKS == 0x30 && AGX_RK_GROW == 0x0d && AGX_RK_TA_PMFLAG == 0x3a && AGX_RK_PM_EXPOSE == 0x32); /* the ids of the monitor lines render 0x3001 / 0x0d01 / 0x3a01 / 0x3201 */
    CHECK_EQ(agx_gpu_render_policy_heap_bytes(&p), 48ull << 20); /* per context: ONE 48 MiB contiguous allocation (AGX UNRESOLVED(contiguous-alloc)) */
    CHECK_EQ(agx_gpu_render_policy_pool_bytes(&p), 16ull << 20); /* of which the growth pool of one job: 32 blocks */
    CHECK_EQ(agx_rnd_knob_default(AGX_RK_PM_BLOCKS), 4u); /* the monitor's default stays the 2 MiB heap, no pool, GROW 0, TA_PMFLAG 0 */
    CHECK_EQ(agx_rnd_knob_default(AGX_RK_GROW), 0u);
    CHECK_EQ(agx_rnd_knob_default(AGX_RK_PM_EXPOSE), 0u);
    CHECK_EQ(agx_rnd_knob_default(AGX_RK_TA_PMFLAG), 0u);
    /* apply_create: the four knobs, replacing hand values (the heap is allocated from them) */
    memset(&c, 0, sizeof c);
    CHECK_EQ(agx_rnd_cfg_set(&c, AGX_RK_PM_BLOCKS, 8), AGX_OK);
    CHECK_EQ(agx_rnd_cfg_set(&c, AGX_RK_GROW, 0), AGX_OK);
    agx_gpu_render_policy_apply_create(&c, &p);
    CHECK(c.v[AGX_RK_PM_BLOCKS] == 96 && c.v[AGX_RK_PM_EXPOSE] == 64 && c.v[AGX_RK_GROW] == 1 && c.v[AGX_RK_TA_PMFLAG] == 1);
    CHECK(c.set[AGX_RK_PM_BLOCKS] && c.set[AGX_RK_PM_EXPOSE] && c.set[AGX_RK_GROW] && c.set[AGX_RK_TA_PMFLAG]);
    /* apply_run: only for a heap that has a pool; a hand value wins */
    memset(&c, 0, sizeof c);
    CHECK(!agx_gpu_render_policy_apply_run(&c, &p)); /* the monitor's default heap: 4 blocks all listed, nothing to answer with */
    CHECK(!c.set[AGX_RK_GROW] && !c.set[AGX_RK_TA_PMFLAG]);
    CHECK_EQ(agx_rnd_cfg_set(&c, AGX_RK_PM_EXPOSE, 4), AGX_OK); /* PM_EXPOSE 4 of the default 4 blocks: still no pool */
    CHECK(!agx_gpu_render_policy_apply_run(&c, &p));
    CHECK_EQ(agx_rnd_cfg_set(&c, AGX_RK_PM_BLOCKS, 96), AGX_OK);
    CHECK(agx_gpu_render_policy_apply_run(&c, &p));
    CHECK(c.v[AGX_RK_GROW] == 1 && c.v[AGX_RK_TA_PMFLAG] == 1);
    memset(&c, 0, sizeof c);
    CHECK_EQ(agx_rnd_cfg_set(&c, AGX_RK_PM_BLOCKS, 96), AGX_OK);
    CHECK_EQ(agx_rnd_cfg_set(&c, AGX_RK_PM_EXPOSE, 4), AGX_OK);
    CHECK_EQ(agx_rnd_cfg_set(&c, AGX_RK_GROW, 0), AGX_OK); /* set by hand to 0 */
    (void)agx_gpu_render_policy_apply_run(&c, &p);
    CHECK_EQ(c.v[AGX_RK_GROW], 0u);
    CHECK_EQ(c.v[AGX_RK_TA_PMFLAG], 1u);
}

TEST(submit_on_a_heap_with_a_pool_turns_the_growth_service_on_and_answers_every_request_with_one_block_without_partial_renders_or_recovery) {
    struct agx_gpu_submit_res r;
    agx_submit_limits l = limits();
    struct agx_chan_ring *dc;
    const unsigned blocks = (unsigned)(g.rnd.allocated ? g.rnd.b[AGX_RB_PMB].bytes / 0x80000u : 0);
    uint32_t w0, rec0;
    unsigned n0;

    ensure_boot();
    CHECK(g.rnd.allocated);
    CHECK_EQ(blocks, 96u); /* the heap was allocated by the light path / device instance under the driver policy */
    CHECK(blocks >= 3);
    submit_expose = blocks - 2; /* two blocks of the allocation are not listed: the pool */
    submit_ctx(0); /* GROW unset: the driver policy sets it for a heap with a pool */
    submit_expose = 0;
    dc = &g.chans.ring[AGX_CHAN_RING_DEVCTL(0)];
    blob_build(1);
    recoveries = 0;
    n0 = (unsigned)g.partial_rec_n;
    rec0 = (uint32_t)g.rec_n;
    w0 = dc->hdr->write;
    ev6_during_job = 2; /* the firmware asks twice */
    CHECK_EQ(agx_gpu_submit_render(&g, blob, blob_len, &l, 20, &r), AGX_OK);
    CHECK_EQ(r.why, AGX_SUBMIT_WHY_NONE);
    CHECK(r.job.done && !r.latched_now && !g.partial_latched);
    CHECK_EQ(g.rnd.exposed, blocks); /* both blocks listed: 2 requests, 2 blocks */
    CHECK_EQ(dc->hdr->write, w0 + 2); /* two devctl 8 replies */
    CHECK_EQ(r.s1_70, 0u);
    CHECK_EQ(r.partial_renders, 0u);
    CHECK_EQ(r.recoveries, 0u);
    CHECK_EQ((unsigned)g.partial_rec_n, n0);
    CHECK_EQ((uint32_t)g.rec_n, rec0);
    CHECK_EQ(recoveries, 0u);
    CHECK(strstr(logtext, "AGX UNRESOLVED(partial-state)") == NULL);
    /* the job after it runs without a recovery as well */
    CHECK_EQ(agx_gpu_submit_render(&g, blob, blob_len, &l, 20, &r), AGX_OK);
    CHECK(r.job.done && r.recoveries == 0 && !g.partial_latched);
    script = SCRIPT_NONE;
}

/* merge of a feature branch (their fallback re-run, the task notes Part A): a refused request with a counted partial render (S1+0x70 1, as on hardware) = recovery, then the SAME pass once more with
 * growth OFF (GROW 0, TA_PMFLAG 0); that run is the result: AGX_OK, grow_rerun, no latch; the instance stays at growth off */
TEST(submit_reruns_a_pass_whose_growth_request_was_refused_once_with_growth_off_after_the_recovery) {
    struct agx_gpu_submit_res r;
    agx_submit_limits l = limits();
    struct agx_chan_ring *dc;
    uint32_t w0, j0, n0;

    submit_ctx(1); /* GROW 1, no PM block left to list: the request is answered "not grown" */
    g.rnd.exposed = 0;
    g.rnd.grow_fallback = 0;
    dc = &g.chans.ring[AGX_CHAN_RING_DEVCTL(0)];
    blob_build(1);
    w0 = dc->hdr->write;
    j0 = g.rnd.job_n;
    n0 = (unsigned)g.partial_rec_n;
    recoveries = 0;
    recover_cycles = 1;
    rec_clears = fw_stops = 1; /* the recovery completes and clears the indicators: the re-run counts none */
    inject_s1_70 = 1;
    ev6_during_job = 1;
    CHECK_EQ(agx_gpu_submit_render(&g, blob, blob_len, &l, 20, &r), AGX_OK);
    CHECK(r.grow_refused && r.grow_rerun && r.grow_fallback_now);
    CHECK_EQ(r.why, AGX_SUBMIT_WHY_NONE);
    CHECK(r.job.done && r.passes_done == 1 && !r.latched_now && !g.partial_latched);
    CHECK_EQ(g.rnd.job_n, j0 + 2u); /* the refused run and its re-run */
    CHECK_EQ(dc->hdr->write, w0 + 1); /* one reply (the refused request); the re-run asked nothing */
    CHECK_EQ(r.partial_renders, 1u);
    CHECK_EQ(r.recoveries, 1u);
    CHECK_EQ((unsigned)g.partial_rec_n, n0 + 1u);
    CHECK_EQ(recoveries, 1u);
    CHECK(g.rnd.cfg.set[AGX_RK_GROW] && g.rnd.cfg.v[AGX_RK_GROW] == 0 && g.rnd.cfg.set[AGX_RK_TA_PMFLAG] && g.rnd.cfg.v[AGX_RK_TA_PMFLAG] == 0); /* the re-run's knobs */
    CHECK(g.rnd.grow_fallback);
    CHECK(strstr(logtext, "the pass runs once more with growth OFF (rerun after refused growth)") != NULL);
    CHECK(strstr(logtext, "rerun after refused growth: completed (0 partial render(s)): this run is the result") != NULL);
    CHECK(strstr(logtext, "AGX UNRESOLVED") == NULL);
    /* a re-run that refuses again cannot happen with growth OFF (no reply is sent); a re-run that never stamps ends as any hung job: latched, AGX_ETIMEDOUT */
    g.rnd.grow_fallback = 0;
    submit_ctx(1);
    g.rnd.exposed = 0;
    blob_build(1);
    rec_clears = fw_stops = 1;
    inject_s1_70 = 1;
    ev6_during_job = 1;
    submit_hang = 0;
    fw_udelay_rerun_hang = 1;
    CHECK_EQ(agx_gpu_submit_render(&g, blob, blob_len, &l, 20, &r), AGX_ETIMEDOUT);
    CHECK(r.grow_refused && r.grow_rerun && r.latched_now && g.partial_latched);
    CHECK_EQ(r.why, AGX_SUBMIT_WHY_HUNG);
    fw_udelay_rerun_hang = 0;
    submit_hang = 0;
    g.partial_latched = 0;
    g.rnd.grow_fallback = 0;
    inject_s1_70 = 0;
    rec_clears = fw_stops = 0;
    script = SCRIPT_NONE;
}

TEST(submit_with_a_used_up_growth_pool_answers_not_grown_and_latches_as_before) {
    struct agx_gpu_submit_res r;
    agx_submit_limits l = limits(), l0 = limits();
    struct agx_chan_ring *dc;
    const unsigned blocks = (unsigned)(g.rnd.allocated ? g.rnd.b[AGX_RB_PMB].bytes / 0x80000u : 0);
    uint32_t w0;

    ensure_boot();
    CHECK(blocks >= 3);
    submit_expose = blocks - 2;
    submit_ctx(0);
    submit_expose = 0;
    dc = &g.chans.ring[AGX_CHAN_RING_DEVCTL(0)];
    blob_build(1);
    w0 = dc->hdr->write;
    ev6_during_job = 3; /* a pool of 2 */
    CHECK_EQ(agx_gpu_submit_render(&g, blob, blob_len, &l, 20, &r), AGX_EIO);
    CHECK_EQ(g.rnd.exposed, blocks);
    CHECK_EQ(dc->hdr->write, w0 + 3); /* the third was answered too (not grown) */
    CHECK(r.latched_now && g.partial_latched && r.grow_refused);
    CHECK_EQ(r.why, AGX_SUBMIT_WHY_GROW_REFUSED);
    CHECK_EQ(r.recoveries, 0u);
    CHECK(strstr(logtext, "growth request was refused") != NULL && strstr(logtext, "the growth pool is used up") != NULL);
    CHECK_EQ(agx_gpu_submit_render(&g, blob, blob_len, &l0, 20, &r), AGX_EPOLICY);
    script = SCRIPT_NONE;
    g.partial_latched = 0;
    CHECK(g.rnd.grow_fallback); /* the instance falls back to growth off after a refused request */
    g.rnd.grow_fallback = 0;
}

TEST(submit_on_the_default_heap_without_a_pool_leaves_the_growth_knobs_alone) {
    struct agx_gpu_submit_res r;
    agx_submit_limits l = limits();

    submit_ctx(0); /* PM_EXPOSE unset: every block is listed */
    blob_build(1);
    CHECK_EQ(agx_gpu_submit_render(&g, blob, blob_len, &l, 20, &r), AGX_OK);
    CHECK(!g.rnd.cfg.set[AGX_RK_GROW] && !g.rnd.cfg.set[AGX_RK_TA_PMFLAG]);
    script = SCRIPT_NONE;
}

/* ---- agx_rj_run: the render job of agxsys from files (core/agx_rndjob.c) over the synthetic container ---- */

static uint8_t rj_rpl[0x3000 + 0x2000], rj_exp[0x40 + 0x80 + 0x8000], rj_rgba[0x20 + 64 * 64 * 4], rj_mask[0x14 + 64 * 64];
static size_t rj_rpl_n, rj_rgba_n, rj_mask_n;

static void rj_w32(uint8_t *b, size_t o, uint32_t v) { memcpy(b + o, &v, 4); }

/* the synthetic container as a bridge container: the ABI blob of one pass after the segment bodies, the submission flag, abi_off / abi_len at 0x2c / 0x30; a pixels-only .exp for the 64 x 64 target (pre-pass
 * run: the tag plane 0x7f), a picture of one colour and a mask of the class asked for; the files struct with the crc of the container */
static struct agx_rj_files rj_files(uint8_t mask_class, int with_mask)
{
    struct agx_rj_files fl;
    static uint8_t px[64 * 64 * 4];
    size_t total = 0x40 + 0x80 + 0x8000;
    size_t n = rpl_synth();

    memcpy(rj_rpl, rpl_img, n);
    blob_build(1);
    memcpy(rj_rpl + n, blob, blob_len);
    rj_w32(rj_rpl, 0xc, 1);
    rj_w32(rj_rpl, 0x2c, (uint32_t)n);
    rj_w32(rj_rpl, 0x30, (uint32_t)blob_len);
    rj_rpl_n = n + blob_len;
    rj_w32(rj_rpl, 0x28, (uint32_t)rj_rpl_n); /* the loader wants the header's total to be the whole file, the ABI blob included */
    memset(rj_exp, 0, sizeof rj_exp);
    memcpy(rj_exp, "AGXEXP02", 8);
    rj_w32(rj_exp, 8, 2); rj_w32(rj_exp, 0xc, 1); rj_w32(rj_exp, 0x10, (uint32_t)total); rj_w32(rj_exp, 0x18, 1);
    { uint64_t gva = 0x10000080000ull; memcpy(rj_exp + 0x40, &gva, 8); }
    rj_w32(rj_exp, 0x48, 0x8000); rj_w32(rj_exp, 0x4c, 0xc0); rj_w32(rj_exp, 0x50, 64); rj_w32(rj_exp, 0x54, 64); rj_w32(rj_exp, 0x58, 70); rj_w32(rj_exp, 0x5c, 1);
    rj_w32(rj_exp, 0x60, 1); rj_w32(rj_exp, 0x40 + 0x28, 0x4000); rj_w32(rj_exp, 0x40 + 0x2c, 0x80); rj_w32(rj_exp, 0x40 + 0x30, 0x7f);
    memcpy(rj_exp + 0x40 + 0x58, "color0", 7);
    rj_w32(rj_exp, 0x14, agx_fbv_crc32(0, rj_exp + 0x40, total - 0x40));
    for (unsigned i = 0; i < sizeof px; i += 4)
        rj_w32(px, i, 0xff2040c0u);
    CHECK_EQ(agx_rgba_make(64, 64, px, rj_rgba, sizeof rj_rgba, &rj_rgba_n), AGX_OK);
    memset(rj_mask, 0, sizeof rj_mask);
    memcpy(rj_mask, "AGXMSK01", 8);
    rj_w32(rj_mask, 8, 64); rj_w32(rj_mask, 0xc, 64);
    memset(rj_mask + 0x14, mask_class, 64 * 64);
    rj_mask_n = sizeof rj_mask;
    memset(&fl, 0, sizeof fl);
    fl.rpl = rj_rpl; fl.rpl_len = rj_rpl_n;
    fl.exp = rj_exp; fl.exp_len = total;
    fl.rgba = rj_rgba; fl.rgba_len = rj_rgba_n;
    fl.mask = with_mask ? rj_mask : NULL; fl.mask_len = with_mask ? rj_mask_n : 0;
    fl.crc = agx_fbv_crc32(0, rj_rpl, rj_rpl_n);
    fl.have_crc = 1;
    return fl;
}

static void rj_prep(void)
{
    ensure_boot();
    CHECK(g.rnd.allocated);
    script = SCRIPT_SUBMIT;
    inject_s2_54 = inject_s1_70 = 0;
    ev6_during_job = 0;
    submit_hang = rec_deaf = fault_once = rec_clears = fw_stops = 0;
    g.dev.rtkit->trace = 0;
    if (g.fw1.dev.rtkit != NULL)
        g.fw1.dev.rtkit->trace = 0;
    g.partial_latched = 0;
    log_reset();
}

TEST(rj_run_refuses_every_bad_file_before_anything_is_staged_or_sent) {
    struct agx_rj_res r;
    struct agx_rj_files fl;
    size_t w0, w1;

    rj_prep();
    (void)fake_os_writes(&f, &w0);
    fl = rj_files(0, 1);
    fl.have_crc = 0;
    CHECK_EQ(agx_rj_run(&g, &fl, 20, &r), AGX_EINVAL);
    CHECK_EQ(r.stage, AGX_RJ_CHECK);
    CHECK_STR(r.why, "no-crc");
    fl = rj_files(0, 1);
    fl.crc ^= 1;
    CHECK_EQ(agx_rj_run(&g, &fl, 20, &r), AGX_EINVAL);
    CHECK_STR(r.why, "crc");
    CHECK(strstr(logtext, "agxsys: render refused before anything was staged: crc") != NULL);
    fl = rj_files(0, 1);
    rj_rpl[0xc] = 0; /* not a submission container (the crc is recomputed so that only the flag speaks) */
    fl.crc = agx_fbv_crc32(0, rj_rpl, rj_rpl_n);
    CHECK_EQ(agx_rj_run(&g, &fl, 20, &r), AGX_EINVAL);
    CHECK_STR(r.why, "not-submission");
    fl = rj_files(0, 1);
    rj_exp[0x18] = 0; /* byte-compare-only .exp: the driver has no byte verdict */
    rj_w32(rj_exp, 0x14, agx_fbv_crc32(0, rj_exp + 0x40, sizeof rj_exp - 0x40));
    CHECK_EQ(agx_rj_run(&g, &fl, 20, &r), AGX_EINVAL);
    CHECK_STR(r.why, "byte-compare-only");
    fl = rj_files(0, 1);
    fl.rgba_len -= 4;
    CHECK_EQ(agx_rj_run(&g, &fl, 20, &r), AGX_EINVAL);
    CHECK_STR(r.why, "rgba");
    fl = rj_files(0, 1);
    rj_mask[8] = 32; /* a mask of another size */
    CHECK_EQ(agx_rj_run(&g, &fl, 20, &r), AGX_EINVAL);
    CHECK_STR(r.why, "mask");
    (void)fake_os_writes(&f, &w1);
    CHECK_EQ(w0, w1); /* no register was written by any refusal */
    CHECK(!g.partial_latched);
    script = SCRIPT_NONE;
}

TEST(rj_run_stages_submits_through_the_core_and_judges_the_target) {
    struct agx_rj_res r;
    struct agx_rj_files fl;
    uint32_t j0;

    rj_prep();
    fl = rj_files(3, 1); /* every pixel of the mask undefined: the verdict skips them all */
    j0 = g.rnd.job_n;
    CHECK_EQ(agx_rj_run(&g, &fl, 20, &r), AGX_OK);
    CHECK_EQ(r.stage, AGX_RJ_DONE);
    CHECK_EQ(r.sub.why, AGX_SUBMIT_WHY_NONE);
    CHECK_EQ(r.sub.passes_done, 1);
    CHECK(r.sub.job.sent && r.sub.job.done);
    CHECK_EQ(g.rnd.job_n, j0 + 1);
    CHECK_EQ(r.abi_len, blob_len);
    CHECK_EQ(r.tgt.w, 64);
    CHECK(r.v.pass);
    CHECK_EQ(r.v.n[3], 64 * 64);
    CHECK_EQ(g.rnd.rpl.npre, 1); /* the pre-pass image of the one target is installed (tag plane run 0x7f) */
    CHECK(g.rnd.rpl.pre[0].nrun == 1 && g.rnd.rpl.pre[0].run[0][0] == 0x4000 && g.rnd.rpl.pre[0].run[0][2] == 0x7f);
    CHECK(strstr(logtext, "agxsys: render container ok: ") != NULL);
    CHECK(strstr(logtext, "agxsys: render submission: status 0, why 0, 1 of 1 pass(es)") != NULL);
    CHECK(strstr(logtext, "agxsys: render pixel verdict PASS 64x64") != NULL);
    CHECK(g.rnd.rpl.on && !g.partial_latched);
    script = SCRIPT_NONE;
}

TEST(rj_run_a_wrong_picture_is_a_fail_verdict_with_counts_not_an_error_status) {
    struct agx_rj_res r;
    struct agx_rj_files fl;

    rj_prep();
    fl = rj_files(0, 0); /* no mask: every pixel must be exact, and the staged target is not the one-colour picture */
    CHECK_EQ(agx_rj_run(&g, &fl, 20, &r), AGX_OK);
    CHECK_EQ(r.stage, AGX_RJ_DONE);
    CHECK(!r.v.pass);
    CHECK(r.v.bad[0] > 0);
    CHECK(!r.v.has_mask);
    CHECK(strstr(logtext, "agxsys: render pixel verdict FAIL 64x64") != NULL);
    CHECK(strstr(logtext, "agxsys: render first differing required pixel (") != NULL);
    script = SCRIPT_NONE;
}

TEST(rj_run_a_job_without_stamps_ends_in_the_submit_stage_latches_and_the_next_run_is_refused_at_once) {
    struct agx_rj_res r;
    struct agx_rj_files fl;
    uint32_t steps;

    rj_prep();
    fl = rj_files(3, 1);
    submit_hang = 1;
    CHECK_EQ(agx_rj_run(&g, &fl, 8, &r), AGX_ETIMEDOUT);
    CHECK_EQ(r.stage, AGX_RJ_SUBMIT);
    CHECK_EQ(r.sub.why, AGX_SUBMIT_WHY_HUNG);
    CHECK(g.partial_latched); /* the core's latch: nothing is sent after a hang */
    CHECK(strstr(logtext, "agxsys: render submission: status") != NULL);
    CHECK(strstr(logtext, "agxsys: render pixel verdict") == NULL); /* no picture of a hung job is judged */
    steps = r.sub.job.steps;
    CHECK(steps <= 8 + 2); /* bounded by the per-job wait */
    log_reset();
    submit_hang = 0;
    CHECK_EQ(agx_rj_run(&g, &fl, 8, &r), AGX_EPOLICY);
    CHECK_EQ(r.stage, AGX_RJ_PREPARE);
    CHECK(strstr(logtext, "agxsys: render not started: prepare status") != NULL);
    g.partial_latched = 0;
    script = SCRIPT_NONE;
}

/* P9HANG round 13: the replay jobs of Apple's two-record capture (tools/agxcap/gen_job.py; artifact only, AGX_RJ_R13_DIR, default the 165 package's replay/) run through agx_rj_run on the scripted
 * firmware: both records pass every staged-memory and target check and are kicked, the target is judged (FAIL here: nothing draws). Missing files SKIP. */
static uint8_t *r13_read(const char *d, const char *name, const char *ext, size_t *n)
{
    char p[600];
    FILE *fp;
    long sz;
    uint8_t *b;

    snprintf(p, sizeof p, "%s/%s.%s", d, name, ext);
    if ((fp = fopen(p, "rb")) == NULL)
        return NULL;
    fseek(fp, 0, SEEK_END);
    sz = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    b = malloc((size_t)sz + 1);
    if (b == NULL || fread(b, 1, (size_t)sz, fp) != (size_t)sz) {
        fclose(fp);
        free(b);
        return NULL;
    }
    fclose(fp);
    *n = (size_t)sz;
    return b;
}

TEST(rj_run_stages_and_kicks_both_records_of_the_round13_replay_jobs) {
    static const char *const names[] = {"rp_pk", "rp_dwm9lit", "rpb_dwm9lit"};
    const char *d = getenv("AGX_RJ_R13_DIR") != NULL ? getenv("AGX_RJ_R13_DIR") : "./scratch/h-artifacts/m2/agx-int-165-hw/replay";
    unsigned seen = 0;

    for (unsigned i = 0; i < 3; i++) {
        struct agx_rj_res r;
        struct agx_rj_files fl;
        size_t cn = 0;
        uint8_t *crc;

        memset(&fl, 0, sizeof fl);
        fl.rpl = r13_read(d, names[i], "rpl", &fl.rpl_len);
        fl.exp = r13_read(d, names[i], "exp", &fl.exp_len);
        fl.rgba = r13_read(d, names[i], "rgba", &fl.rgba_len);
        crc = r13_read(d, names[i], "crc", &cn);
        if (fl.rpl && fl.exp && fl.rgba && crc) {
            seen++;
            rj_prep();
            CHECK_EQ(agx_rj_parse_crc((const char *)crc, cn, &fl.crc), AGX_OK);
            fl.have_crc = 1;
            if (i == 2 && seen > 1) { /* form b (our VAs, own buffer) after an arena replay of the same boot: refused before anything is staged; the hardware runs it first in a fresh boot */
                CHECK_EQ(agx_rj_run(&g, &fl, 20, &r), AGX_EINVAL);
                CHECK_EQ(r.stage, AGX_RJ_STAGE);
                CHECK(strstr(logtext, "an arena replay was staged in this boot and this one needs its own buffer") != NULL);
                printf("  %s: refused after an arena replay of the same boot (needs a fresh boot)\n", names[i]);
            } else {
                CHECK_EQ(agx_rj_run(&g, &fl, 20, &r), AGX_OK);
                CHECK_EQ(r.stage, AGX_RJ_DONE);
                CHECK_EQ(r.sub.why, AGX_SUBMIT_WHY_NONE);
                CHECK_EQ(r.sub.passes, 2);
                CHECK_EQ(r.sub.passes_done, 2);
                CHECK(r.tgt.w == 512 && r.tgt.h == 512);
                CHECK(strstr(logtext, "agxsys: render submission: status 0, why 0, 2 of 2 pass(es)") != NULL);
                CHECK(strstr(logtext, "agxsys: render pixel verdict") != NULL);
                printf("  %s: 2 of 2 records kicked on the scripted firmware, target 0x%llx judged %s\n", names[i], (unsigned long long)r.tgt.gpu, r.v.pass ? "PASS" : "FAIL (nothing draws here)");
            }
            script = SCRIPT_NONE;
        }
        free((void *)fl.rpl); free((void *)fl.exp); free((void *)fl.rgba); free(crc);
    }
    if (seen == 0)
        agx_skip("the round-13 replay jobs are not in AGX_RJ_R13_DIR (tools/agxcap/gen_job.py)");
}

/* ---- CompletionMode 1 over the scripted firmware (COMPLETION-IRQ.md section 7) ---- */

static void dpc_signals(fake_os *ff) { ff->wake_pending = 1; } /* the firmware's stamp write + mailbox word reached the DPC */

TEST(light_compute_in_completion_mode_one_sleeps_for_the_stamp_and_gives_the_poll_result) {
    struct agx_gpu_light_job r;
    unsigned udelays0;

    ensure_boot();
    CHECK(g.dm_done);
    fake_os_enable_wake(&f);
    f.on_wake = dpc_signals;
    g.compl_mode = 1;
    g.compl_slice_us = 1000;
    memset(&g.cstat, 0, sizeof g.cstat);
    udelays0 = f.udelays;
    script = SCRIPT_COMPUTE;
    CHECK_EQ(agx_gpu_light_compute(&g, 3, 20, &r), AGX_EIO); /* same verdict as the poll test: the stamp is there, the out buffer untouched */
    CHECK_EQ(r.outcome, AGX_GPU_JOB_DONE);
    CHECK_EQ(r.bad, 64);
    CHECK(f.wake_waits >= 1);
    CHECK(g.cstat.woken >= 1);
    CHECK_EQ(g.cstat.done_after_wake, 1);
    CHECK_EQ(g.cstat.timeouts, 0);
    (void)udelays0; /* the kick path itself may still use short udelays (mailbox sends); the wait does not */
    script = SCRIPT_NONE;
}

TEST(light_compute_in_completion_mode_one_without_a_stamp_times_out_by_the_clock_like_the_poll_loop) {
    struct agx_gpu_light_job r;
    uint64_t c0;

    ensure_boot();
    f.on_wake = NULL;
    c0 = f.clock_ticks;
    script = SCRIPT_NONE;
    CHECK_EQ(agx_gpu_light_compute(&g, 3, 3, &r), AGX_ETIMEDOUT);
    CHECK(r.outcome == AGX_GPU_JOB_HUNG);
    CHECK(g.cstat.timeouts >= 3);
    CHECK(f.clock_ticks - c0 >= 3 * 24000);
    g.compl_mode = 0;
    f.os.wake_wait = NULL;
    f.os.wake_signal = NULL;
    f.clock_on = 0;
}

/* ---- COMPUTE.md: agx_gpu_submit_compute_proc ---- */
static struct agx_gpu_rctx crc;
static agx_cmd_compute crec;
#define CS_VA AGX_CS_VA_BASE
#define DATA_VA (AGX_CS_VA_BASE + 0x40000ull)

static void compute_ctx(void)
{
    ensure_boot();
    script = SCRIPT_COMPUTE;
    g.selfstop_off = 0; /* KMDLATCH: default on; the tests that preset REC_ST at the entry switch it off */
    g.partial_latched = g.latch_hung = 0;
    g.ksm.gen_layout = 1;
    g.uctx[0].ready = 1;
    memset(&crc, 0, sizeof crc);
    crc.ready = 1;
    crc.ctx = 1;
    crc.rnd.queues = 1;
    crc.rnd.hw[0] = crc.rnd.hw[1] = 5;
    agx_vmap_init(&pvm);
    CHECK_EQ(agx_vmap_add(&pvm, CS_VA, 0x910000000ull, AGX_CS_BYTES), AGX_OK);
    CHECK_EQ(agx_vmap_add(&pvm, DATA_VA, 0x920000000ull, 0x4000), AGX_OK);
    cache_calls[0] = cache_calls[1] = 0;
    memset(&crec, 0, sizeof crec);
    crec.cs.va = CS_VA;
    crec.cs.size = AGX_CS_BYTES;
    crec.groups[0] = 4; crec.groups[1] = crec.groups[2] = 1;
    crec.local[0] = 64; crec.local[1] = crec.local[2] = 1;
    crec.ndata = 1;
    crec.data[0].va = DATA_VA;
    crec.data[0].size = 0x1000;
    log_reset();
}

static void compute_blob(void)
{
    CHECK_EQ(agx_submit_build_compute(blob, sizeof blob, AGX_UMD_USC_EXEC_BASE, &crec, &blob_len), 0);
    CHECK_EQ(blob_len, AGX_SUBMIT_COMPUTE_SIZE);
}

/* the value of register reg in list 0 of the last CL record */
static int cl_reg0(uint32_t reg, uint64_t *v)
{
    const uint8_t *l = (const uint8_t *)g.ksm.b[AGX_KSM_B_CL].va + AGX_KSM_CL_REC + AGX_CL_LIST0_OFF;

    for (unsigned i = 0; i < 40; i++) {
        uint32_t w;

        memcpy(&w, l + 12 * i, 4);
        if ((w & 0x3fff8u) == reg) {
            memcpy(v, l + 12 * i + 4, 8);
            return 1;
        }
    }
    return 0;
}

/* DWMSEG.md: the compute path checks the same way: a process with more than 40 VA-disjoint runs launches */
TEST(compute_proc_launches_for_a_process_with_more_than_40_va_runs) {
    struct agx_gpu_submit_res r;
    agx_submit_limits l = limits();

    compute_ctx();
    for (unsigned i = 0; i < 46; i++)
        CHECK_EQ(agx_vmap_add(&pvm, 0x1000ea00000ull + 0x20000ull * i, 0xa00000000ull + 0x100000ull * i, 0x10000), AGX_OK);
    CHECK(vm_runs(&pvm) > AGX_RPL_MAXSEG);
    compute_blob();
    CHECK_EQ(agx_gpu_submit_compute_proc(&g, &crc, &pvm, cache_cb, NULL, blob, blob_len, &l, 20, &r), AGX_OK);
    CHECK_EQ(r.why, AGX_SUBMIT_WHY_NONE);
    crec.data[0].va = 0x1000ea10000ull; /* the gap between two surfaces: not mapped */
    compute_blob();
    CHECK_EQ(agx_gpu_submit_compute_proc(&g, &crc, &pvm, cache_cb, NULL, blob, blob_len, &l, 20, &r), AGX_EINVAL);
    CHECK_EQ(r.why, AGX_SUBMIT_WHY_RANGE);
}

TEST(compute_proc_runs_one_launch_from_the_process_buffer_and_names_it_in_the_job_registers) {
    struct agx_gpu_submit_res r;
    agx_submit_limits l = limits();
    uint64_t v;
    uint64_t n0;

    compute_ctx();
    compute_blob();
    n0 = g.nops;
    CHECK_EQ(agx_gpu_submit_compute_proc(&g, &crc, &pvm, cache_cb, NULL, blob, blob_len, &l, 20, &r), AGX_OK);
    CHECK_EQ(r.why, AGX_SUBMIT_WHY_NONE);
    CHECK_EQ(r.passes_done, 1);
    CHECK_EQ(g.nops, n0 + 1);
    CHECK(cache_calls[0] == 1 && cache_calls[1] == 1);
    CHECK_EQ(g.ctx_sel, 0); /* context 0 again */
    CHECK(cl_reg0(0x1a420, &v) && v == CS_VA);                      /* the CDM control stream */
    CHECK(cl_reg0(0x1a510, &v) && v == CS_VA + AGX_CS_SLOTS_OFF);   /* the slot region */
    CHECK(cl_reg0(0x1a4d0, &v) && v == CS_VA + AGX_CS_SLOTS_OFF);
    CHECK(cl_reg0(0x1a4d8, &v) && v == CS_VA + AGX_CS_SLOTS_OFF + 8);
    CHECK(cl_reg0(0x1a4e8, &v) && v == CS_VA + AGX_CS_SLOTS_OFF + 24);
    CHECK(crc.rnd.queues == 1); /* no recovery: the render registration stays */
    script = SCRIPT_NONE;
}

/* PERF.md section 6: a chain blob of three records is ONE job (one nop, the control stream of record 0), one clean before and one invalidate after; with CacheScope bit 0 and CPU_CLEAN_EXCEPT_CS the
 * clean covers the three CS buffers only; a record whose CS buffer is not mapped refuses the whole chain before anything is sent */
static void cache_any(void *ctx, const struct agx_vmap_ext *e, unsigned n, int phase)
{
    (void)ctx; (void)e; (void)n;
    cache_calls[phase]++;
}

TEST(compute_proc_runs_a_chain_as_one_job_from_the_first_records_stream) {
    struct agx_gpu_submit_res r;
    agx_submit_limits l = limits();
    agx_cmd_compute ch[3];
    uint64_t v, n0;

    compute_ctx();
    for (unsigned i = 1; i < 3; i++)
        CHECK_EQ(agx_vmap_add(&pvm, CS_VA + i * 0x100000ull, 0x930000000ull + i * AGX_CS_BYTES, AGX_CS_BYTES), AGX_OK);
    for (unsigned i = 0; i < 3; i++) {
        ch[i] = crec;
        ch[i].cs.va = CS_VA + i * 0x100000ull;
    }
    CHECK_EQ(agx_submit_build_compute_chain(blob, sizeof blob, AGX_UMD_USC_EXEC_BASE, ch, 3, &blob_len), 0);
    n0 = g.nops;
    CHECK_EQ(agx_gpu_submit_compute_proc(&g, &crc, &pvm, cache_any, NULL, blob, blob_len, &l, 20, &r), AGX_OK);
    CHECK_EQ(r.passes, 3);
    CHECK_EQ(r.passes_done, 3);
    CHECK_EQ(g.nops, n0 + 1);
    CHECK(cache_calls[0] == 1 && cache_calls[1] == 1);
    CHECK_EQ(r.c0_bytes, 3 * AGX_CS_BYTES + 0x4000);          /* no hint: every extent */
    CHECK(cl_reg0(0x1a420, &v) && v == CS_VA);                  /* record 0's control stream */
    g.cache_scope = 1;
    CHECK_EQ(agx_submit_set_cache_hints(blob, blob_len, AGX_SUBMIT_FLAGS_CACHE_HINTS), 0);
    CHECK_EQ(agx_gpu_submit_compute_proc(&g, &crc, &pvm, cache_any, NULL, blob, blob_len, &l, 20, &r), AGX_OK);
    CHECK_EQ(r.c0_bytes, 3 * AGX_CS_BYTES);                    /* the three CS buffers */
    CHECK(cache_calls[1] == 1);                                 /* NO_CPU_READ: no invalidate */
    g.cache_scope = 0;
    agx_vmap_init(&pvm);
    CHECK_EQ(agx_vmap_add(&pvm, CS_VA, 0x910000000ull, AGX_CS_BYTES), AGX_OK);
    CHECK_EQ(agx_vmap_add(&pvm, DATA_VA, 0x920000000ull, 0x4000), AGX_OK);
    CHECK_EQ(agx_vmap_add(&pvm, CS_VA + 0x100000ull, 0x930000000ull, AGX_CS_BYTES), AGX_OK);   /* record 2's buffer is not mapped */
    n0 = g.nops;
    CHECK_EQ(agx_gpu_submit_compute_proc(&g, &crc, &pvm, cache_any, NULL, blob, blob_len, &l, 20, &r), AGX_EINVAL);
    CHECK_EQ(r.why, AGX_SUBMIT_WHY_RANGE);
    CHECK_EQ(g.nops, n0);
    script = SCRIPT_NONE;
}

/* PERF.md section 7 (compute cache scope): a compute blob with a range table. CacheScope bit 0: the clean covers clean[] and the CS buffer, the invalidate the UAV range of inval[] only, LAT2 scoped;
 * NO_CPU_READ skips the invalidate; CacheScope 0 keeps the full phases; a chain cleans its three CS buffers with the table */
TEST(compute_proc_with_a_range_table_cleans_the_cpu_writes_and_invalidates_the_uavs_only) {
    struct agx_gpu_submit_res r;
    agx_submit_limits l = limits();
    const uint64_t up_va = DATA_VA + 0x100000ull, uav_va = DATA_VA + 0x200000ull;
    agx_va_range cl = { up_va, 0x2000, 0 }, iv = { uav_va, 0x40000, 0 };
    agx_cmd_compute ch[3];
    size_t nl = 0;

    compute_ctx();
    CHECK_EQ(agx_vmap_add(&pvm, up_va, 0x940000000ull, 0x8000), AGX_OK);
    CHECK_EQ(agx_vmap_add(&pvm, uav_va, 0x950000000ull, 0x40000), AGX_OK);
    compute_blob();
    CHECK_EQ(agx_submit_add_ranges(blob, sizeof blob, blob_len, &cl, 1, &iv, 1, &nl), 0);
    g.cache_scope = 0;
    CHECK_EQ(agx_gpu_submit_compute_proc(&g, &crc, &pvm, cache_any, NULL, blob, nl, &l, 20, &r), AGX_OK);
    CHECK_EQ(r.c0_bytes, AGX_CS_BYTES + 0x4000 + 0x8000 + 0x40000);     /* the switch off: every extent */
    CHECK_EQ(r.c1_bytes, AGX_CS_BYTES + 0x4000 + 0x8000 + 0x40000);
    CHECK(!r.scoped);
    g.cache_scope = 1;
    cache_calls[0] = cache_calls[1] = 0;
    CHECK_EQ(agx_gpu_submit_compute_proc(&g, &crc, &pvm, cache_any, NULL, blob, nl, &l, 20, &r), AGX_OK);
    CHECK(r.scoped);
    CHECK_EQ(r.c0_bytes, 0x2000 + AGX_CS_BYTES);                          /* the CPU-written range and the CS buffer */
    CHECK_EQ(r.c1_bytes, 0x40000);                                        /* the UAV allocation */
    CHECK(cache_calls[0] == 2 && cache_calls[1] == 1);                    /* one hook call per piece */
    CHECK_EQ(agx_submit_set_cache_hints(blob, nl, AGX_SUBMIT_FLAGS_NO_CPU_READ), 0);
    CHECK_EQ(agx_gpu_submit_compute_proc(&g, &crc, &pvm, cache_any, NULL, blob, nl, &l, 20, &r), AGX_OK);
    CHECK(cache_calls[1] == 1);                                           /* NO_CPU_READ: no invalidate */
    for (unsigned i = 1; i < 3; i++)
        CHECK_EQ(agx_vmap_add(&pvm, CS_VA + i * 0x100000ull, 0x960000000ull + i * AGX_CS_BYTES, AGX_CS_BYTES), AGX_OK);
    for (unsigned i = 0; i < 3; i++) {
        ch[i] = crec;
        ch[i].cs.va = CS_VA + i * 0x100000ull;
    }
    CHECK_EQ(agx_submit_build_compute_chain(blob, sizeof blob, AGX_UMD_USC_EXEC_BASE, ch, 3, &blob_len), 0);
    CHECK_EQ(agx_submit_add_ranges(blob, sizeof blob, blob_len, &cl, 1, &iv, 1, &nl), 0);
    CHECK_EQ(agx_gpu_submit_compute_proc(&g, &crc, &pvm, cache_any, NULL, blob, nl, &l, 20, &r), AGX_OK);
    CHECK_EQ(r.passes_done, 3);
    CHECK_EQ(r.c0_bytes, 0x2000 + 3 * AGX_CS_BYTES);
    CHECK_EQ(r.c1_bytes, 0x40000);
    g.cache_scope = 0;
    script = SCRIPT_NONE;
}

TEST(compute_proc_refuses_before_anything_is_sent) {
    struct agx_gpu_submit_res r;
    agx_submit_limits l = limits();
    uint64_t n0;

    compute_ctx();
    compute_blob();
    n0 = g.nops;
    CHECK_EQ(agx_gpu_submit_compute_proc(&g, &crc, NULL, NULL, NULL, blob, blob_len, &l, 20, &r), AGX_EINVAL);
    crc.ready = 0;
    CHECK_EQ(agx_gpu_submit_compute_proc(&g, &crc, &pvm, NULL, NULL, blob, blob_len, &l, 20, &r), AGX_EPOLICY);
    CHECK_EQ(r.why, AGX_SUBMIT_WHY_NOT_READY);
    crc.ready = 1;
    g.uctx[0].ready = 0;
    CHECK_EQ(agx_gpu_submit_compute_proc(&g, &crc, &pvm, NULL, NULL, blob, blob_len, &l, 20, &r), AGX_EPOLICY);
    g.uctx[0].ready = 1;
    g.partial_latched = 1;
    CHECK_EQ(agx_gpu_submit_compute_proc(&g, &crc, &pvm, NULL, NULL, blob, blob_len, &l, 20, &r), AGX_EPOLICY);
    CHECK_EQ(r.why, AGX_SUBMIT_WHY_LATCHED);
    g.partial_latched = 0;
    CHECK_EQ(agx_gpu_submit_compute_proc(&g, &crc, &pvm, NULL, NULL, blob, blob_len - 1, &l, 20, &r), AGX_EINVAL); /* size */
    CHECK_EQ(r.why, AGX_SUBMIT_WHY_BLOB);
    blob_build(1); /* a render blob is not a compute blob */
    CHECK_EQ(agx_gpu_submit_compute_proc(&g, &crc, &pvm, NULL, NULL, blob, AGX_SUBMIT_COMPUTE_SIZE, &l, 20, &r), AGX_EINVAL);
    CHECK_EQ(r.why, AGX_SUBMIT_WHY_BLOB);
    compute_blob();
    /* a CS buffer or data extent the process has not mapped */
    crec.data[0].va = DATA_VA + 0x3800; /* runs 0x800 past the mapped 0x4000 */
    crec.data[0].size = 0x1000;
    compute_blob();
    CHECK_EQ(agx_gpu_submit_compute_proc(&g, &crc, &pvm, cache_cb, NULL, blob, blob_len, &l, 20, &r), AGX_EINVAL);
    CHECK_EQ(r.why, AGX_SUBMIT_WHY_RANGE);
    crec.data[0].va = DATA_VA;
    agx_vmap_init(&pvm);
    CHECK_EQ(agx_vmap_add(&pvm, DATA_VA, 0x920000000ull, 0x4000), AGX_OK); /* no CS buffer */
    compute_blob();
    CHECK_EQ(agx_gpu_submit_compute_proc(&g, &crc, &pvm, cache_cb, NULL, blob, blob_len, &l, 20, &r), AGX_EINVAL);
    CHECK_EQ(r.why, AGX_SUBMIT_WHY_RANGE);
    agx_vmap_init(&pvm);
    CHECK_EQ(agx_gpu_submit_compute_proc(&g, &crc, &pvm, cache_cb, NULL, blob, blob_len, &l, 20, &r), AGX_EUNRESOLVED); /* nothing mapped */
    CHECK_EQ(r.why, AGX_SUBMIT_WHY_STAGE);
    CHECK_EQ(g.nops, n0);
    CHECK(cache_calls[0] == 0);
    script = SCRIPT_NONE;
}

TEST(compute_proc_without_a_stamp_is_reported_hung) {
    struct agx_gpu_submit_res r;
    agx_submit_limits l = limits();

    compute_ctx();
    compute_blob();
    script = SCRIPT_NONE; /* the stamp never appears; the recovery handshake is not answered */
    CHECK_EQ(agx_gpu_submit_compute_proc(&g, &crc, &pvm, cache_cb, NULL, blob, blob_len, &l, 3, &r), AGX_ETIMEDOUT);
    CHECK_EQ(r.why, AGX_SUBMIT_WHY_HUNG);
    CHECK_EQ(g.ctx_sel, 0);
    CHECK(cache_calls[1] == 1);
}

TEST(compute_proc_recovered_hang_drops_the_instances_render_registration) {
    struct agx_gpu_submit_res r;
    agx_submit_limits l = limits();
    volatile uint32_t *st = (volatile uint32_t *)(agx_gpu_rec_blk(&g) + AGX_GPU_REC_ST);

    compute_ctx();
    compute_blob();
    *st = 1;
    g.selfstop_off = 1; /* KMDLATCH: REC_ST is preset at the entry here to stand for a park during the job; K2 would latch it at the entry (see kmdlatch_k2_*) */
    ((volatile uint32_t *)(agx_gpu_rec_blk(&g) + AGX_GPU_REC_CNT))[0] = 1 + (uint32_t)g.rec_n;
    recoveries = 0;
    recover_cycles = 2;
    script = SCRIPT_RECOVER;
    CHECK_EQ(agx_gpu_submit_compute_proc(&g, &crc, &pvm, NULL, NULL, blob, blob_len, &l, 3, &r), AGX_ETIMEDOUT);
    CHECK_EQ(r.why, AGX_SUBMIT_WHY_HUNG);
    CHECK_EQ(recoveries, 2);
    CHECK(!crc.rnd.queues && crc.rnd.hw[0] == 0 && crc.rnd.hw[1] == 0); /* registered again by its next render */
    CHECK_EQ(g.ctx_sel, 0);
    script = SCRIPT_NONE;
    recover_cycles = 1;
}


TEST(render_in_completion_mode_one_sleeps_in_the_queue_setup_and_the_run_loop_and_counts_them) {
    struct agx_gpu_light_render r;
    size_t n = rpl_synth();

    ensure_boot();
    CHECK(g.dm_done);
    fake_os_enable_wake(&f);
    f.on_wake = dpc_signals;
    g.compl_mode = 1;
    g.compl_slice_us = 1000;
    g.nap_miss = 0;
    memset(&g.cstat, 0, sizeof g.cstat);
    script = SCRIPT_RENDER_Q;
    CHECK_EQ(agx_gpu_light_render(&g, rpl_img, n, NULL, 0, 1, 3, &r), AGX_ETIMEDOUT); /* no stamps: the run loop sleeps its whole budget */
    CHECK(g.cstat.waits >= 2); /* queue setup + run loop */
    CHECK(f.wake_waits >= 1);
    CHECK(g.cstat.woken >= 1);
    script = SCRIPT_RENDER;
    memset(&g.cstat, 0, sizeof g.cstat);
    f.wake_waits = 0;
    CHECK_EQ(agx_gpu_light_render(&g, rpl_img, n, NULL, 0, 2, 20, &r), AGX_OK);
    CHECK(r.done);
    CHECK(f.wake_waits >= 1); /* the render loop slept instead of stalling */
    CHECK(g.cstat.woken >= 1);
    CHECK_EQ(g.cstat.done_after_wake, 1);
    CHECK_EQ(g.cstat.timeouts, 0);
    CHECK_EQ(g.nap_miss, 0);
    script = SCRIPT_NONE;
}

TEST(render_in_completion_mode_one_falls_back_to_polling_after_three_jobs_that_ended_by_a_timeout) {
    struct agx_gpu_light_render r;
    size_t n = rpl_synth();
    unsigned w0;

    ensure_boot();
    f.on_wake = NULL; /* the firmware raises no interrupt */
    g.compl_mode = 1;
    g.nap_miss = 0;
    memset(&g.cstat, 0, sizeof g.cstat);
    script = SCRIPT_RENDER;
    CHECK_EQ(agx_gpu_light_render(&g, rpl_img, n, NULL, 0, 3, 20, &r), AGX_OK);
    CHECK_EQ(g.cstat.woken, 0);
    CHECK(g.cstat.done_after_timeout >= 1);
    CHECK_EQ(g.nap_miss, 1);
    g.nap_miss = 3; /* blind: the loops poll with udelay again, byte for byte mode 0 */
    w0 = f.wake_waits;
    CHECK_EQ(agx_gpu_light_render(&g, rpl_img, n, NULL, 0, 4, 20, &r), AGX_OK);
    CHECK_EQ(f.wake_waits, w0);
    g.compl_mode = 0;
    f.os.wake_wait = NULL;
    f.os.wake_signal = NULL;
    f.clock_on = 0;
    script = SCRIPT_NONE;
}


TEST(light_stop_is_refused_logs_unresolved_restart_and_touches_nothing) {
    size_t n0, n1;
    const struct agx_gpu g0 = g;

    ensure_boot();
    (void)fake_os_writes(&f, &n0);
    CHECK_EQ(agx_gpu_light_stop(&g), AGX_EPOLICY);
    (void)fake_os_writes(&f, &n1);
    CHECK_EQ(n0, n1);
    CHECK(strstr(logtext, "AGX UNRESOLVED(restart)") != NULL);
    CHECK(g.ready == g0.ready && g.ksm_on == g0.ksm_on && g.rings == g0.rings);
    CHECK(g.uat.fw_live);
    script = SCRIPT_NONE;
    fake_fw_detach(&f1);
    fake_fw_detach(&f0);
}

/* ---- ICACHE.md: devctl records the macOS way (power-assert cookie) and the 0x33 payload ---- */
static agx_chan_record ic_hdr;
static uint8_t ic_entries[256 * 64];
static unsigned ic_kicks;
static agx_status ic_kick(agx_dev *dev, unsigned role, uint64_t word)
{
    (void)dev; (void)role; (void)word;
    ic_kicks++;
    ic_hdr.read = ic_hdr.write; /* the scripted firmware consumes at once */
    return AGX_OK;
}

static void ic_setup(struct agx_gpu *gg, fake_os *fo, uint8_t *cfg)
{
    memset(gg, 0, sizeof *gg);
    memset(&ic_hdr, 0, sizeof ic_hdr);
    memset(ic_entries, 0, sizeof ic_entries);
    ic_kicks = 0;
    fake_os_init(fo);
    gg->dev.os = &fo->os;
    gg->dev.chans = &gg->chans;
    gg->chans.submission_enabled = 1;
    gg->chans.send_kick = ic_kick;
    gg->chans.ring[AGX_CHAN_RING_DEVCTL(0)].hdr = &ic_hdr;
    gg->chans.ring[AGX_CHAN_RING_DEVCTL(0)].entries = ic_entries;
    gg->chans.ring[AGX_CHAN_RING_DEVCTL(0)].entry_size = 64;
    gg->fw.res[AGX_FWRES_CFG].va = cfg;
}

TEST(devctl_power_assert_mask_is_the_macos_intersection_and_only_counted_opcodes) {
    CHECK(agx_devctl_pwr_asserted(0x33) && agx_devctl_pwr_asserted(0x08));
    CHECK(!agx_devctl_pwr_asserted(0x1b) && !agx_devctl_pwr_asserted(0x00) && !agx_devctl_pwr_asserted(0x0b) && !agx_devctl_pwr_asserted(0x40));
    for (uint32_t op = 0; op < 0x40; op++)
        if (agx_devctl_pwr_asserted(op))
            CHECK(agx_devctl_counted(op)); /* every asserted opcode is counted into e718 by the firmware */
    CHECK_EQ(AGX_DEVCTL_PWR_ASSERT_MASK, 0x1e0cdbe39cf847ffULL & 0x1e0c1be390c007feULL);
}

TEST(devctl_cookie_bump_is_an_unaligned_little_endian_increment_at_0x1c99) {
    static uint8_t cfg[0x1ca0];

    memset(cfg, 0xa5, sizeof cfg);
    cfg[0x1c99] = 0xff; cfg[0x1c9a] = 0x00; cfg[0x1c9b] = 0x00; cfg[0x1c9c] = 0x00;
    CHECK_EQ(agx_devctl_pwr_cookie_bump(cfg), 0x100u);
    CHECK(cfg[0x1c99] == 0 && cfg[0x1c9a] == 1 && cfg[0x1c9b] == 0 && cfg[0x1c9c] == 0);
    CHECK(cfg[0x1c98] == 0xa5 && cfg[0x1c9d] == 0xa5); /* neighbours untouched */
}

TEST(icache_invalidate_sends_three_0x33_records_each_with_a_cookie_bump_and_the_u64_context) {
    static uint8_t cfg[0x1ca0];
    struct agx_gpu *gg = calloc(1, sizeof *gg);
    fake_os fo;
    static const uint32_t want[3] = {2, 0, 1};

    memset(cfg, 0, sizeof cfg);
    ic_setup(gg, &fo, cfg);
    agx_gpu_icache_invalidate(gg, 1);
    CHECK_EQ(ic_kicks, 3u);
    CHECK_EQ(ic_hdr.write, 3u);
    CHECK_EQ(gg->icache_inv_done, 3u);
    CHECK_EQ(gg->pwr_cookie_bumps, 3u);
    CHECK_EQ((unsigned)cfg[0x1c99], 3u);
    for (unsigned i = 0; i < 3; i++) {
        const uint8_t *e = ic_entries + 64 * i;
        uint32_t op, t;
        uint64_t c;

        memcpy(&op, e, 4); memcpy(&t, e + 4, 4); memcpy(&c, e + 8, 8);
        CHECK_EQ(op, 0x33u);
        CHECK_EQ(t, want[i]);
        CHECK_EQ(c, 1ull);
    }
    /* the knobs: no invalidate at all, or the records without the cookie */
    ic_setup(gg, &fo, cfg);
    memset(cfg, 0, sizeof cfg);
    gg->icache_inv_off = 1;
    agx_gpu_icache_invalidate(gg, 1);
    CHECK_EQ(ic_kicks, 0u);
    ic_setup(gg, &fo, cfg);
    gg->devctl_no_pwr_cookie = 1;
    agx_gpu_icache_invalidate(gg, 2);
    CHECK_EQ(ic_kicks, 3u);
    CHECK_EQ((unsigned)cfg[0x1c99], 0u);
    /* PERF.md section 6 (IcacheInv 2): the same three records and kicks, only the last one waited */
    ic_setup(gg, &fo, cfg);
    gg->icache_wait_last = 1;
    agx_gpu_icache_invalidate(gg, 1);
    CHECK_EQ(ic_kicks, 3u);
    CHECK_EQ(ic_hdr.write, 3u);
    CHECK_EQ(gg->icache_inv_done, 3u);
    free(gg);
}

TEST(devctl_send_refuses_role_1_opcodes_and_a_disabled_ring_without_touching_it) {
    static uint8_t cfg[0x1ca0];
    struct agx_gpu *gg = calloc(1, sizeof *gg);
    fake_os fo;
    agx_devctl_entry de = {.opcode = 0x0b}; /* role 1 */

    ic_setup(gg, &fo, cfg);
    CHECK_EQ(agx_gpu_devctl_send(gg, &de, 100, NULL), AGX_EINVAL);
    gg->chans.submission_enabled = 0;
    de.opcode = 0x33;
    CHECK_EQ(agx_gpu_devctl_send(gg, &de, 100, NULL), AGX_EINVAL);
    CHECK_EQ(ic_hdr.write, 0u);
    CHECK_EQ(gg->pwr_cookie_bumps, 0u);
    free(gg);
}

/* REFUSE-FENCE-0x119.md: dxgmms2 28000 bugchecks 0x119 P1 0xD on every DXGK_INTERRUPT_DMA_FAULTED, so every finished request is told DMA_COMPLETED; only a late result
 * (the watchdog already told dxgkrnl) and an engine reset's abort are not reported by the thread */
TEST(report_rule_every_finished_request_is_completed_never_faulted) {
    CHECK(agx_subq_report_completes(AGX_SQR_COMPLETED));
    CHECK(agx_subq_report_completes(AGX_SQR_FAULTED));
    CHECK(!agx_subq_report_completes(AGX_SQR_NONE));
    CHECK(!agx_subq_report_completes(AGX_SQR_ABORTED));
}

/* VidSchiVerifyDriverReportedFenceId (dxgmms2 28000, rva 15b98): a DMA_COMPLETED id is accepted only after the last completed and not after the last submitted (else 0x119 P1 1) */
static int vidsch_accept(uint32_t *last_done, uint32_t last_sub, uint32_t id)
{
    if ((int32_t)(id - *last_done) <= 0 || (int32_t)(id - last_sub) > 0)
        return 0;
    *last_done = id;
    return 1;
}

/* run 150 (r150v0): fence 5 ran, fence 6 was refused by the range check (core status 1, forced to AGX_OK by the thread), fence 7 ran and the firmware reported a type-4 fault (AGX_EIO,
 * why FAULT). 1.4.198 told dxgkrnl DMA_FAULTED for 7 and dxgmms2 bugchecked 0x119 (0xd, 0, 0, 7). Now each of 5, 6, 7 is completed exactly once, in fence order, inside VidSch's window. */
TEST(run150_refused_then_faulted_fences_are_each_completed_once_in_fence_order) {
    struct agx_subq q;
    struct agx_dmafence df = {0};
    int blob[3], idx[3];
    const agx_status result[3] = {AGX_OK, AGX_OK /* REFUSED: st = AGX_OK in agx_wddm_sq_thread */, AGX_EIO};
    const enum agx_subq_report want[3] = {AGX_SQR_COMPLETED, AGX_SQR_COMPLETED, AGX_SQR_FAULTED};
    uint32_t vs_done = 4, told = 0;

    agx_subq_init(&q);
    for (unsigned k = 0; k < 3; k++) {
        idx[k] = agx_subq_push(&q, 5 + k, 0, 0, NULL, &blob[k], 4);
        CHECK(idx[k] >= 0);
    }
    CHECK_EQ(agx_dmafence_submit(&df, 4), AGX_OK);
    CHECK_EQ(agx_dmafence_complete(&df, 4), AGX_OK);
    for (unsigned k = 0; k < 3; k++)
        CHECK_EQ(agx_dmafence_submit(&df, 5 + k), AGX_OK);
    for (unsigned k = 0; k < 3; k++) {
        enum agx_subq_report rep;

        CHECK_EQ(agx_subq_take(&q, 100 + k), idx[k]);
        rep = agx_subq_finish(&q, idx[k], result[k]);
        CHECK_EQ(rep, want[k]);
        CHECK(agx_subq_report_completes(rep));
        CHECK_EQ(agx_dmafence_complete(&df, 5 + k), AGX_OK);
        CHECK(vidsch_accept(&vs_done, 7, 5 + k));
        told++;
        CHECK_EQ(agx_subq_finish(&q, idx[k], result[k]), AGX_SQR_NONE); /* never twice */
        agx_subq_release(&q, idx[k]);
    }
    CHECK_EQ(told, 3u);
    CHECK_EQ(vs_done, 7u);
    CHECK_EQ(agx_dmafence_current(&df), 7u);
    CHECK_EQ(q.last_reported_fence, 7u);
    CHECK(q.n_ok == 2 && q.n_failed == 1);
    CHECK_EQ(q.n_render_in, q.n_render_out);
    CHECK(!vidsch_accept(&vs_done, 7, 6)); /* the model itself: a repeat below the last completed is the P1 1 bugcheck */
}

/* ---- agx-p1 (M2-PREP 61): 31 render slots, one firmware-VA extent each; a failed create is resumed, not leaked ---- */
static size_t p1_fail_bytes; /* 0 = off; else the next allocation of exactly this size fails (once) */
static void *(*p1_real_alloc)(agx_os *, size_t, size_t, uint64_t *);
static void *p1_alloc(agx_os *os, size_t bytes, size_t align, uint64_t *pa)
{
    if (p1_fail_bytes != 0 && bytes == p1_fail_bytes) {
        p1_fail_bytes = 0;
        return NULL;
    }
    return p1_real_alloc(os, bytes, align, pa);
}

TEST(thirty_one_render_slots_fit_the_extent_table_and_a_failed_create_is_resumed_not_leaked) {
    static struct agx_gpu_rctx_pool p;
    const struct agx_gpu_render_policy drv = agx_gpu_render_policy_driver();
    struct agx_gpu_rctx *rc;
    struct agx_gpu_rctx_res res;
    unsigned n0, n_fail;
    uint64_t resv, wr_dev, wr_uat;

    ensure_boot();
    CHECK(g.dm_done);
    g.ksm.gen_layout = 1;
    g.compl_mode = 0;
    f.on_udelay = light_udelay;
    f.on_wake = NULL;
    g.partial_latched = g.latch_hung = 0;
    for (unsigned k = 0; k < AGX_GPU_UCTX_N; k++) /* earlier tests mark context 1 ready by hand (compute_ctx) without its tables */
        if (g.uctx[k].uat.os == NULL)
            g.uctx[k].ready = 0;
    /* ~0.5 GiB of fake coherent memory lands at heap addresses whose fake PAs pass 2^47: the Windows-RAM bound of the boot config is not what this test is about */
    wr_dev = g.dev.winram_top;
    wr_uat = g.dev.uat->winram_top;
    g.dev.winram_top = 0;
    g.dev.uat->winram_top = 0;
    script = SCRIPT_RENDER_Q;
    agx_gpu_rctx_pool_init(&p);
    CHECK_EQ(agx_gpu_rctx_pool_set_limit(&p, 31), 31u);
    n0 = g.mm.n;
    /* slot 0 */
    log_reset();
    CHECK_EQ(agx_gpu_rctx_pool_acquire(&g, &p, NULL, 20, &drv, &rc, &res), AGX_OK);
    if (rc == NULL) {
        fprintf(stderr, "%s\n", logtext);
        return;
    }
    CHECK_EQ(g.mm.n, n0 + 1); /* one extent for the 16 firmware-side maps of the instance */
    CHECK(rc->rnd.fw_resv != 0 && rc->rnd.done_mask == (1u << AGX_RB_COUNT) - 1);
    for (unsigned i = 0; i < AGX_RB_COUNT; i++)
        CHECK(rc->rnd.b[i].fwva >= rc->rnd.fw_resv && rc->rnd.b[i].fwva + rc->rnd.b[i].bytes <= rc->rnd.fw_resv + rc->rnd.fw_resv_bytes);
    /* slot 1 (a light slot): the heap's memory (8 MiB, buffer AGX_RB_PMB) is refused: the slot is kept for a resume, nothing was registered */
    p1_real_alloc = f.os.alloc_coherent;
    f.os.alloc_coherent = p1_alloc;
    p1_fail_bytes = agx_gpu_render_policy_heap_bytes(&(struct agx_gpu_render_policy){.heap_blocks = AGX_GPU_POLICY_LIGHT_HEAP_BLOCKS});
    CHECK_EQ(agx_gpu_rctx_pool_acquire(&g, &p, NULL, 20, &drv, &rc, &res), AGX_ENOMEM);
    CHECK_EQ(p.state[1], (unsigned)AGX_RSLOT_RETRY);
    CHECK(res.alloc_done && !res.chan_done && p.rc[1].resume);
    CHECK_EQ(p.rc[1].rnd.done_mask, (1u << AGX_RB_PMB) - 1);
    n_fail = g.mm.n;
    resv = p.rc[1].rnd.fw_resv;
    CHECK(strstr(logtext, "slot 1 (context 2) create failed") != NULL && strstr(logtext, "kept for a resume") != NULL);
    /* the next acquire resumes slot 1: same reservation, no new extent */
    p1_fail_bytes = 0;
    CHECK_EQ(agx_gpu_rctx_pool_acquire(&g, &p, NULL, 20, &drv, &rc, &res), AGX_OK);
    CHECK(rc == &p.rc[1] && p.state[1] == AGX_RSLOT_LIVE && !rc->resume);
    CHECK_EQ(rc->rnd.fw_resv, resv);
    CHECK_EQ(g.mm.n, n_fail);
    CHECK_EQ(rc->owners, 1u);
    f.os.alloc_coherent = p1_real_alloc;
    /* slots 2..30 */
    for (unsigned k = 2; k < 31; k++) {
        CHECK_EQ(agx_gpu_rctx_pool_acquire(&g, &p, NULL, 20, &drv, &rc, &res), AGX_OK);
        CHECK(rc == &p.rc[k]);
    }
    CHECK_EQ(agx_gpu_rctx_pool_live(&p), 31u);
    CHECK_EQ(g.mm.n, n0 + 31);
    CHECK(g.mm.n <= AGX_MM_MAX_EXT);
    CHECK_EQ(agx_gpu_rctx_pool_acquire(&g, &p, NULL, 20, &drv, &rc, &res), AGX_EPOLICY); /* the 32nd: the limit, not the table */
    g.dev.winram_top = wr_dev;
    g.dev.uat->winram_top = wr_uat;
    script = SCRIPT_NONE;
}

/* the windows of slots 0 .. n-1 unmapped in context 0 (a pool of an earlier test left its slots there, as an earlier driver instance does) */
static void unmap_slot_windows(unsigned n)
{
    const _Bool live = g.mm.uat->fw_live;

    g.mm.uat->fw_live = 0;
    for (unsigned k = 0; k < n; k++)
        (void)agx_uat_unmap(g.mm.uat, agx_rnd_s6_window(k), agx_rnd_s6_window_bytes(agx_rnd_s6_window(k)));
    g.mm.uat->fw_live = live;
}

/* SWAPFIX (G-SWAP 162): a slot an earlier instance made and did not carry over keeps its firmware registration; making it again crashed the firmware */
TEST(a_never_made_slot_whose_window_an_earlier_instance_mapped_is_quarantined_and_the_next_slot_is_made) {
    static struct agx_gpu_rctx_pool p;
    const struct agx_gpu_render_policy drv = agx_gpu_render_policy_driver();
    struct agx_gpu_rctx *rc = NULL;
    struct agx_gpu_rctx_res res;
    uint64_t pa = 0, wr_dev = g.dev.winram_top, wr_uat = g.dev.uat->winram_top;

    ensure_boot();
    unmap_slot_windows(4);
    CHECK(agx_alloc_coherent(&f.os, AGX_UAT_PAGE, AGX_UAT_PAGE, &pa) != NULL);
    CHECK_EQ(agx_uat_map(g.mm.uat, agx_rnd_s6_window(0) + 0x10000, pa, AGX_UAT_PAGE, AGX_UAT_CLASS_GPU_RW), AGX_OK);
    g.dev.winram_top = 0;
    g.dev.uat->winram_top = 0;
    script = SCRIPT_RENDER_Q;
    agx_gpu_rctx_pool_init(&p);
    (void)agx_gpu_rctx_pool_set_limit(&p, 4);
    log_reset();
    CHECK_EQ(agx_gpu_rctx_pool_acquire(&g, &p, NULL, 20, &drv, &rc, &res), AGX_OK);
    CHECK(rc == &p.rc[1]);
    CHECK_EQ(p.state[0], (unsigned)AGX_RSLOT_BROKEN);
    CHECK(strstr(logtext, "slot 0 (context 1) was made by an earlier driver instance") != NULL);
    script = SCRIPT_NONE;
    g.dev.winram_top = wr_dev;
    g.dev.uat->winram_top = wr_uat;
    unmap_slot_windows(4);
}

TEST(a_create_refused_before_anything_was_allocated_leaves_the_slot_free_and_resumes_give_up_after_the_retry_limit) {
    static struct agx_gpu_rctx_pool p;
    struct agx_gpu_rctx *rc;
    struct agx_gpu_rctx_res res;
    const _Bool ready = g.ready;

    unmap_slot_windows(4);
    agx_gpu_rctx_pool_init(&p);
    (void)agx_gpu_rctx_pool_set_limit(&p, 4);
    g.ready = 0; /* rctx_ctx refuses: nothing allocated */
    CHECK_EQ(agx_gpu_rctx_pool_acquire(&g, &p, NULL, 20, NULL, &rc, &res), AGX_EPOLICY);
    CHECK_EQ(p.state[0], (unsigned)AGX_RSLOT_FREE);
    g.ready = ready;
    /* a half-made slot whose resumes keep failing ends BROKEN after AGX_GPU_RCTX_RETRIES */
    p.state[0] = AGX_RSLOT_RETRY;
    p.rc[0].resume = 1;
    p.rc[0].slot = 1; /* belongs to another slot: every resume is refused */
    p.rc[0].ctx = 2;
    for (unsigned i = 1; i < AGX_GPU_RCTX_RETRIES; i++) {
        CHECK_EQ(agx_gpu_rctx_pool_acquire(&g, &p, NULL, 20, NULL, &rc, &res), AGX_EINVAL);
        CHECK_EQ(p.state[0], (unsigned)AGX_RSLOT_RETRY);
    }
    CHECK_EQ(agx_gpu_rctx_pool_acquire(&g, &p, NULL, 20, NULL, &rc, &res), AGX_EINVAL);
    CHECK_EQ(p.state[0], (unsigned)AGX_RSLOT_BROKEN);
}

/* PERF.md item 2: the CS-buffer part of the extent list (the clean of a compute job with AGX_SUBMIT_FLAGS_CPU_CLEAN_EXCEPT_CS) */
TEST(vmap_clip_keeps_only_the_range_and_its_physical_offsets) {
    const struct agx_vmap_ext e[3] = {{0x10000, 0x800000, 0x20000, 0, 0}, {0x30000, 0x900000, 0x10000, 0, 0}, {0x100000, 0xa00000, 0x1000000, 0, 0}};
    struct agx_vmap_ext o[2];

    CHECK_EQ(agx_vmap_clip(e, 3, 0x20000, 0x18000, o, 2), 2);
    CHECK(o[0].va == 0x20000 && o[0].pa == 0x810000 && o[0].bytes == 0x10000);
    CHECK(o[1].va == 0x30000 && o[1].pa == 0x900000 && o[1].bytes == 0x8000);
    CHECK_EQ(agx_vmap_clip(e, 3, 0x40000, 0x10000, o, 2), 0);            /* a hole: nothing */
    CHECK_EQ(agx_vmap_clip(e, 3, 0x10000, 0x200000, o, 2), -1);          /* three pieces do not fit two: the caller falls back to every extent */
    CHECK_EQ(agx_vmap_clip(e, 3, 0x10000, 0, o, 2), 0);
}

/* ---- PERF.md section 9: KickOnce, KickSpinUs, LAT4 over the scripted firmware ---- */

static void cq_records_of_the_job(fake_os *fo)
{
    uint64_t *cq = (uint64_t *)g.ksm.b[AGX_KSM_B_CQ0 + 1].va; /* CQ 1: the search covers all four */
    const uint64_t base = 0x1000;

    (void)fo;
    if (cq == NULL || g.rnd.last_ta_ts == 0)
        return;
    for (unsigned j = 0; j < 2; j++) {
        uint64_t *r = cq + (size_t)(5 + j) * 8u;

        r[0] = agx_kicklat_rec_encode(g.rnd.kick_q[j], j ? g.rnd.last_3d_ts : g.rnd.last_ta_ts, 2) | 0x10u;
        r[1] = 0x20;
        r[4] = base + 100 * j;
        r[5] = base + 100 * j + 40;
    }
}

static unsigned wake_words_since(size_t from, size_t *to)
{
    size_t n, i;
    const struct fake_os_write *w = fake_os_writes(&f, &n);
    unsigned c = 0;

    for (i = from; i < n; i++)
        if (w[i].addr == ASC + AGX_ASC_INBOX0_DATA0 && w[i].value == AGX_KICK_KSM_WAKE)
            c++;
    *to = n;
    return c;
}

TEST(kick_once_sends_one_wake_word_per_render_job_and_off_sends_two) {
    struct agx_gpu_light_render r;
    size_t n = rpl_synth(), m0, m1;

    ensure_boot();
    script = SCRIPT_RENDER;
    g.kick_once = 0;
    (void)wake_words_since(0, &m0);
    CHECK_EQ(agx_gpu_light_render(&g, rpl_img, n, NULL, 0, 40, 20, &r), AGX_OK);
    CHECK(r.done);
    CHECK_EQ(wake_words_since(m0, &m1), 2u); /* default: one per queue, as before */
    g.kick_once = 1;
    CHECK_EQ(agx_gpu_light_render(&g, rpl_img, n, NULL, 0, 41, 20, &r), AGX_OK);
    CHECK(r.done);
    CHECK_EQ(wake_words_since(m1, &m0), 1u);
    g.kick_once = 0;
    script = SCRIPT_NONE;
}

TEST(kick_spin_finds_the_stamps_without_the_nap_and_a_job_that_never_stamps_ends_the_spin) {
    struct agx_gpu_light_render r;
    size_t n = rpl_synth();
    uint32_t h0, m0;

    ensure_boot();
    script = SCRIPT_RENDER;
    g.kick_spin_us = 200;
    h0 = g.kick_spin_hits;
    m0 = g.kick_spin_miss;
    CHECK_EQ(agx_gpu_light_render(&g, rpl_img, n, NULL, 0, 42, 20, &r), AGX_OK);
    CHECK(r.done);
    CHECK_EQ(g.kick_spin_hits - h0, 1u);
    CHECK_EQ(g.kick_spin_miss, m0);
    script = SCRIPT_NONE; /* no stamp ever: the spin ends by its bound (rounds), then the normal loop times out */
    CHECK_EQ(agx_gpu_light_render(&g, rpl_img, n, NULL, 0, 43, 2, &r), AGX_ETIMEDOUT);
    CHECK_EQ(g.kick_spin_miss - m0, 1u);
    g.kick_spin_us = 0;
}

TEST(kick_lat_records_the_cq_stamps_of_both_entries_and_off_records_nothing) {
    struct agx_gpu_light_render r;
    size_t n = rpl_synth();
    uint32_t j0;

    ensure_boot();
    script = SCRIPT_RENDER;
    j0 = g.kl.jobs;
    CHECK_EQ(agx_gpu_light_render(&g, rpl_img, n, NULL, 0, 44, 20, &r), AGX_OK);
    CHECK_EQ(g.kl.jobs, j0); /* switch off: no record */
    g.kick_lat = 1;
    fw_udelay = cq_records_of_the_job;
    CHECK_EQ(agx_gpu_light_render(&g, rpl_img, n, NULL, 0, 45, 20, &r), AGX_OK);
    fw_udelay = NULL;
    CHECK_EQ(g.kl.jobs, j0 + 1);
    CHECK_EQ(g.kl.armed, 0u);
    CHECK_EQ(g.kl.which, 2u);
    CHECK_EQ(g.kl.found, 3u);
    CHECK(g.kl.ts[0] == g.rnd.last_ta_ts && g.kl.ts[1] == g.rnd.last_3d_ts);
    CHECK(g.kl.start[0] == 0x1000 && g.kl.end[0] == 0x1028 && g.kl.start[1] == 0x1064 && g.kl.end[1] == 0x108c);
    CHECK(g.kl.cursor[1] == 7u); /* after the 3D record */
    g.kick_lat = 0;
    script = SCRIPT_NONE;
}

TEST(job_stamps_push_the_cq_stamps_of_each_render_job_into_the_ring) {
    /* PERF.md section 13 (JobStamps = kick_lat bit 1): the LAT4 record without a line, one ring entry per render job */
    struct agx_gpu_light_render r;
    struct agx_jobstamp e[4];
    size_t n = rpl_synth();
    uint64_t n0 = g.js.n, total = 0;

    ensure_boot();
    script = SCRIPT_RENDER;
    CHECK_EQ(agx_gpu_light_render(&g, rpl_img, n, NULL, 0, 46, 20, &r), AGX_OK);
    CHECK(g.js.n == n0); /* off: nothing pushed */
    g.kick_lat = 2;
    fw_udelay = cq_records_of_the_job;
    CHECK_EQ(agx_gpu_light_render(&g, rpl_img, n, NULL, 0, 47, 20, &r), AGX_OK);
    fw_udelay = NULL;
    CHECK(g.js.n == n0 + 1);
    CHECK_EQ(agx_jobstamp_read(&g.js, n0, e, 4, &total), 1u);
    CHECK(e[0].seq == n0 && e[0].found == 3 && e[0].which == 2);
    CHECK(e[0].ta_start == 0x1000 && e[0].ta_end == 0x1028 && e[0].d3_start == 0x1064 && e[0].d3_end == 0x108c);
    g.kick_lat = 0;
    script = SCRIPT_NONE;
}

/* P9HANG round 14: the replay jobs of one design-b set (one common extent set: tools/agxcap/gen_job.py --extents, gen_dumpjob.py --extents; artifact only, AGX_RJ_R14_DIR, default the
 * 165d run dir's replay/), in the hardware order of HW-STEPS-B2. In a fresh instance the first job gets its own buffer (first own-buffer replay), every later one is restaged in place
 * (design b, no new mapping) and kicks all its records: rpb2_1_pk (1, Apple's blur record alone at our VAs), rpb2_pk (2), rpb2_1_dwm9lit (1), rpb2_dwm9lit (2), then rpc_b00 (1, our
 * own blur submission: part 1's form c, rebuilt on the same set). It boots the scripted firmware afresh (no replay staged yet, as on the hardware, where the boot ran only DDI jobs), so
 * it is the LAST test of this file (no fork: the fake firmware runs on threads). Missing files SKIP. */
TEST(rj_run_stages_and_kicks_the_round14_jobs_in_one_instance) {
    const char *d = getenv("AGX_RJ_R14_DIR") != NULL ? getenv("AGX_RJ_R14_DIR") : "./scratch/h-artifacts/m2/agx-int-165d-hw/replay";
    static const char *const names0[] = {"rpb2_1_pk", "rpb2_pk", "rpb2_1_dwm9lit", "rpb2_dwm9lit", "rpc_b00"};
    static const unsigned recs0[] = {1, 2, 1, 2, 1};
    const char *names[64];
    unsigned recs[64], n = 0, own_nseg = 0;
    static char line[64][96];
    char path[512];
    FILE *of;

    /* round 15: <dir>/ORDER (one job name per line, the hardware order) replaces the round-14 list; the record count comes from each container's ABI blob */
    snprintf(path, sizeof path, "%s/ORDER", d);
    of = fopen(path, "r");
    if (of != NULL) {
        while (n < 64 && fgets(line[n], sizeof line[n], of) != NULL) {
            line[n][strcspn(line[n], "\r\n")] = 0;
            if (line[n][0]) { names[n] = line[n]; recs[n] = 0; n++; }
        }
        fclose(of);
    } else {
        for (n = 0; n < 5; n++) { names[n] = names0[n]; recs[n] = recs0[n]; }
    }

    for (unsigned i = 0; i < n; i++) {
        struct agx_rj_res r;
        struct agx_rj_files fl;
        size_t cn = 0;
        uint8_t *crc;

        memset(&fl, 0, sizeof fl);
        fl.rpl = r13_read(d, names[i], "rpl", &fl.rpl_len);
        fl.exp = r13_read(d, names[i], "exp", &fl.exp_len);
        fl.rgba = r13_read(d, names[i], "rgba", &fl.rgba_len);
        crc = r13_read(d, names[i], "crc", &cn);
        if (!(fl.rpl && fl.exp && fl.rgba && crc)) {
            free((void *)fl.rpl); free((void *)fl.exp); free((void *)fl.rgba); free(crc);
            agx_skip("the round-14 jobs are not in AGX_RJ_R14_DIR (tools/agxcap/gen_job.py, gen_dumpjob.py)");
            return;
        }
        if (i == 0) { /* the fresh boot: channels (SCRIPT_DM), then the render buffers and queues (SCRIPT_RENDER_Q), as the first tests of this file bring them up */
            enum agx_gpu_job_outcome oc;

            booted = 0;
            ensure_boot();
            script = SCRIPT_DM;
            CHECK_EQ(agx_gpu_light_queue_setup(&g, 20), AGX_OK);
            script = SCRIPT_RENDER_Q;
            CHECK_EQ(agx_gpu_light_render_prepare(&g, 20, "round 14", &oc), AGX_OK);
            CHECK(g.rnd.allocated && g.rnd.queues);
        }
        script = SCRIPT_SUBMIT;
        inject_s2_54 = inject_s1_70 = 0;
        ev6_during_job = 0;
        submit_hang = rec_deaf = fault_once = rec_clears = fw_stops = 0;
        g.partial_latched = 0;
        log_reset();
        if (!recs[i]) { /* the ABI blob's pass count (container header: abi offset at +0x2c) */
            uint32_t abi;

            memcpy(&abi, fl.rpl + 0x2c, 4);
            memcpy(&recs[i], fl.rpl + abi + 8, 4);
        }
        CHECK(agx_rj_parse_crc((const char *)crc, cn, &fl.crc) == AGX_OK);
        fl.have_crc = 1;
        CHECK(agx_rj_run(&g, &fl, 20, &r) == AGX_OK);
        CHECK(r.stage == AGX_RJ_DONE && r.sub.why == AGX_SUBMIT_WHY_NONE && r.sub.passes == recs[i] && r.sub.passes_done == recs[i]);
        CHECK(r.tgt.w == 512 && r.tgt.h == 512);
        {
            char want[96];

            snprintf(want, sizeof want, "agxsys: render submission: status 0, why 0, %u of %u pass(es)", recs[i], recs[i]);
            CHECK(strstr(logtext, want) != NULL);
        }
        CHECK(g.rnd.rpl.own.have && !g.rnd.rpl.arena);
        if (i == 0) {
            own_nseg = g.rnd.rpl.own.nseg;
            CHECK(strstr(logtext, "design b") == NULL);
        } else {
            CHECK(strstr(logtext, "design b: restaged in place into the own buffer") != NULL);
            CHECK(g.rnd.rpl.own.nseg == own_nseg); /* no new mapping */
        }
        printf("  %s: %u of %u record(s) kicked on the scripted firmware (%s), target 0x%llx judged %s\n", names[i], recs[i], recs[i], i ? "design b, in place" : "own buffer", (unsigned long long)r.tgt.gpu,
               r.v.pass ? "PASS" : "FAIL (nothing draws here)");
        free((void *)fl.rpl); free((void *)fl.exp); free((void *)fl.rgba); free(crc);
    }
    script = SCRIPT_NONE;
}

/* ---- SLOTPARK (P9HANG round 24): context slots across an in-place swap, over the scripted firmware ---- */
static void *sp_adopt(agx_os *os, uint64_t pa, size_t bytes)
{
    return fake_os_pa_to_va((fake_os *)os, pa, bytes);
}

static uint64_t sp_cpa(agx_os *os, const void *va)
{
    fake_os *ff = (fake_os *)os;

    for (unsigned i = 0; i < ff->nblocks; i++)
        if ((const uint8_t *)va >= (const uint8_t *)ff->blocks[i].va && (const uint8_t *)va < (const uint8_t *)ff->blocks[i].va + ff->blocks[i].bytes)
            return ff->blocks[i].pa + (uint64_t)((const uint8_t *)va - (const uint8_t *)ff->blocks[i].va);
    return 0;
}

static volatile uint32_t *sp_stamp(const struct agx_gpu_rctx *rc, unsigned q)
{
    const unsigned id = q ? AGX_RK_Q_3D : AGX_RK_Q_TA;

    return rec_w(&g, AGX_KSM_B_STAMP, 4 * (uint32_t)(rc->rnd.cfg.set[id] ? rc->rnd.cfg.v[id] : agx_rnd_knob_default(id)));
}

/* the job of slot sp_late_slot stamps on the sp_late_after-th delay of the stop's wait */
static struct agx_gpu_rctx_pool sp_pool;
static unsigned sp_late_slot, sp_late_after, sp_delays;

static void sp_udelay(fake_os *fo)
{
    (void)fo;
    if (++sp_delays == sp_late_after) {
        const struct agx_gpu_rctx *rc = &sp_pool.rc[sp_late_slot];

        *sp_stamp(rc, 0) = rc->rnd.val_ta;
        *sp_stamp(rc, 1) = rc->rnd.val_3d;
    }
}

static uint32_t sp_dm_writes(void)
{
    return g.chans.ring[AGX_CHAN_RING_DM(AGX_DM_TA, 0)].hdr->write + g.chans.ring[AGX_CHAN_RING_DM(AGX_DM_3D, 0)].hdr->write;
}

TEST(a_swap_with_thirty_one_live_slots_carries_every_parked_one_and_the_next_instance_makes_thirty_contexts_without_registering_a_queue_pair_again) {
    static struct agx_gpu_rctx_pool p2;
    static struct agx_desc d;
    const struct agx_gpu_render_policy drv = agx_gpu_render_policy_driver();
    struct agx_gpu_rctx *rc = NULL;
    struct agx_gpu_rctx_res res;
    uint64_t xpa = 0, wr_dev, wr_uat;
    unsigned dropped = 9, nr, q;
    uint32_t regs_before;
    const unsigned late = 5, hung = 6;

    booted = 0; /* a boot of its own: the earlier render tests leaked their extents (fw_live) and the slots' state; this group's last test */
    ensure_boot();
    CHECK_EQ(boot_st, AGX_OK);
    g.ksm.gen_layout = 1;
    g.compl_mode = 0;
    f.on_wake = NULL;
    wr_dev = g.dev.winram_top;
    wr_uat = g.dev.uat->winram_top;
    unmap_slot_windows(31);
    for (unsigned k = 0; k < AGX_GPU_UCTX_N; k++)
        g.uctx[k] = (struct agx_ksm_uctx){0};
    g.dev.winram_top = 0;
    g.dev.uat->winram_top = 0;
    f.os.adopt_coherent = sp_adopt; /* the reserved range: every fake block is inside the descriptor's pool below */
    f.os.coherent_pa = sp_cpa;
    script = SCRIPT_RENDER_Q;
    f.on_udelay = light_udelay;
    agx_gpu_rctx_pool_init(&sp_pool);
    (void)agx_gpu_rctx_pool_set_limit(&sp_pool, 31);
    regs_before = sp_dm_writes();
    for (unsigned k = 0; k < 31; k++) {
        CHECK_EQ(agx_gpu_rctx_pool_acquire(&g, &sp_pool, NULL, 20, &drv, &rc, &res), AGX_OK);
        CHECK(rc == &sp_pool.rc[k] && res.chan_done);
    }
    CHECK(sp_dm_writes() != regs_before); /* a create registers its queue pair: the count below sees a registration */
    CHECK_EQ(agx_gpu_rctx_pool_live(&sp_pool), 31u);
    script = SCRIPT_NONE;
    /* two jobs in flight at the stop: slot 5's stamps arrive during the stop's wait, slot 6's never (a hang) */
    for (unsigned k = late; k <= hung; k++) {
        struct agx_gpu_rctx *r = &sp_pool.rc[k];

        r->rnd.val_ta = *sp_stamp(r, 0) + 4u;
        r->rnd.val_3d = *sp_stamp(r, 1) + 4u;
    }
    sp_late_slot = late;
    sp_late_after = 3;
    sp_delays = 0;
    f.on_udelay = sp_udelay;
    log_reset();
    /* the stop (agx_life_detach): park every slot, then the slot block, the descriptor's pool fields, the capture */
    CHECK_EQ(agx_gpu_rctx_pool_park_all(&g, &sp_pool), 1u);
    CHECK_EQ(sp_pool.state[late], (unsigned)AGX_RSLOT_PARKED);
    CHECK_EQ(sp_pool.state[hung], (unsigned)AGX_RSLOT_DYING);
    CHECK_EQ(sp_delays, AGX_GPU_RCTX_STOP_WAIT_US / AGX_GPU_RCTX_STOP_STEP_US); /* bounded: the hung job is given up after the whole wait */
    CHECK(strstr(logtext, "slot 6 (context 7) could not be parked at the stop") != NULL && strstr(logtext, "its last job did not stamp in the stop's wait") != NULL);
    CHECK(strstr(logtext, "slot 5 (context 6) could not be parked") == NULL);
    memset(&d, 0, sizeof d);
    CHECK_EQ(agx_desc_rctx_reserve(&g, &sp_pool, &xpa), AGX_OK);
    d.pool_pa = 0;
    d.pool_high = d.pool_used = d.pool_bytes = UINT64_MAX >> 1;
    nr = agx_desc_capture_rctx(&d, &g, &sp_pool, &xpa);
    CHECK_EQ(nr, 30u);
    CHECK(strstr(logtext, "render slot 6 (state 5, ctx 7) is not parked") != NULL);
    /* the next instance: a fresh pool and fresh user contexts over the same firmware and context 0 */
    for (unsigned k = 0; k < AGX_GPU_UCTX_N; k++)
        g.uctx[k] = (struct agx_ksm_uctx){0};
    agx_gpu_rctx_pool_init(&p2);
    (void)agx_gpu_rctx_pool_set_limit(&p2, 31);
    log_reset();
    CHECK_EQ(agx_attach_adopt_rctx(&d, &g, &p2, &dropped), AGX_OK);
    CHECK_EQ(dropped, 0u);
    CHECK(strstr(logtext, "render slots: 30 adopted (0 of them through kept blocks outside the pool), 0 dropped") != NULL);
    q = agx_gpu_rctx_pool_quarantine_stale(&g, &p2);
    CHECK_EQ(q, 1u); /* only the hung slot: its registration stays, it is never made again */
    CHECK_EQ(p2.state[hung], (unsigned)AGX_RSLOT_BROKEN);
    /* thirty new contexts: every one reuses a carried slot, none registers a queue pair */
    script = SCRIPT_RENDER_Q;
    f.on_udelay = light_udelay;
    regs_before = sp_dm_writes();
    for (unsigned n = 0; n < 30; n++) {
        CHECK_EQ(agx_gpu_rctx_pool_acquire(&g, &p2, NULL, 20, &drv, &rc, &res), AGX_OK);
        CHECK(rc != NULL && rc != &p2.rc[hung] && !res.chan_done);
    }
    CHECK_EQ(sp_dm_writes(), regs_before);
    CHECK_EQ(agx_gpu_rctx_pool_live(&p2), 30u);
    CHECK_EQ(agx_gpu_rctx_pool_acquire(&g, &p2, NULL, 20, &drv, &rc, &res), AGX_EPOLICY); /* the 31st: the hung slot stays quarantined */
    script = SCRIPT_NONE;
    f.os.adopt_coherent = NULL;
    f.os.coherent_pa = NULL;
    g.dev.winram_top = wr_dev;
    g.dev.uat->winram_top = wr_uat;
    for (unsigned k = 0; k < AGX_GPU_UCTX_N; k++)
        g.uctx[k].ready = 0;
    unmap_slot_windows(31);
}

/* ---- SLOTPARK2 (P9HANG round 27): released slots and pool-overflow slots across repeated swaps ---- */
/* slots from the 4th on get their big buffers from "OS memory" outside the pool (the WDDM overflow, agx-int-173: "overflow 3 block(s)" from live contexts 4 on): PA bit 41 marks them */
#define SP2_OVF (1ull << 41)
static void *(*sp2_alloc_orig)(agx_os *os, size_t bytes, size_t align, uint64_t *out_pa);
static _Bool sp2_ovf_on;

static void *sp2_alloc(agx_os *os, size_t bytes, size_t align, uint64_t *out_pa)
{
    void *v = sp2_alloc_orig(os, bytes, align, out_pa);

    if (v != NULL && sp2_ovf_on && bytes > AGX_UAT_PAGE) {
        f.blocks[f.nblocks - 1].pa |= SP2_OVF;
        *out_pa |= SP2_OVF;
    }
    return v;
}

/* the reserved range: never an overflow block */
static void *sp2_adopt(agx_os *os, uint64_t pa, size_t bytes)
{
    return (pa & SP2_OVF) ? NULL : fake_os_pa_to_va((fake_os *)os, pa, bytes);
}

/* the M5's adopt_kept: the PA-only lookup refused every overflow block (agx-int-173) */
static void *sp2_kept_pa(agx_os *os, uint64_t pa, size_t bytes)
{
    (void)os; (void)pa; (void)bytes;
    return NULL;
}

/* adopt_kept_va: the recorded address translates to the PA (MmGetPhysicalAddress page by page) */
static void *sp2_kept_va(agx_os *os, uint64_t va, uint64_t pa, size_t bytes)
{
    void *v = fake_os_pa_to_va((fake_os *)os, pa, bytes);

    return (pa & SP2_OVF) && v != NULL && v == (void *)(uintptr_t)va ? v : NULL;
}

static unsigned sp2_bits(uint32_t m)
{
    unsigned n = 0;

    for (; m != 0; m &= m - 1)
        n++;
    return n;
}

TEST(three_swaps_with_eight_slots_released_before_each_carry_every_slot_and_the_next_instance_makes_thirty_one_contexts_without_registering_a_queue_pair_again) {
    static struct agx_gpu_rctx_pool pools[2];
    static struct agx_desc d;
    const struct agx_gpu_render_policy drv = agx_gpu_render_policy_driver();
    struct agx_gpu_rctx *rc = NULL;
    struct agx_gpu_rctx_res res;
    struct agx_gpu_rctx_pool *p = &pools[0];
    uint64_t xpa = 0, wr_dev, wr_uat;
    unsigned dropped = 9, nr, q;
    uint32_t regs_before;

    booted = 0;
    ensure_boot();
    CHECK_EQ(boot_st, AGX_OK);
    g.ksm.gen_layout = 1;
    g.compl_mode = 0;
    f.on_wake = NULL;
    wr_dev = g.dev.winram_top;
    wr_uat = g.dev.uat->winram_top;
    unmap_slot_windows(31);
    for (unsigned k = 0; k < AGX_GPU_UCTX_N; k++)
        g.uctx[k] = (struct agx_ksm_uctx){0};
    g.dev.winram_top = 0;
    g.dev.uat->winram_top = 0;
    sp2_alloc_orig = f.os.alloc_coherent;
    f.os.alloc_coherent = sp2_alloc;
    f.os.adopt_coherent = sp2_adopt;
    f.os.coherent_pa = sp_cpa;
    f.os.adopt_kept = sp2_kept_pa;
    f.os.adopt_kept_va = sp2_kept_va;
    script = SCRIPT_RENDER_Q;
    f.on_udelay = light_udelay;
    agx_gpu_rctx_pool_init(p);
    (void)agx_gpu_rctx_pool_set_limit(p, 31);
    for (unsigned k = 0; k < 31; k++) {
        sp2_ovf_on = k >= 3;
        CHECK_EQ(agx_gpu_rctx_pool_acquire(&g, p, NULL, 20, &drv, &rc, &res), AGX_OK);
        CHECK(rc == &p->rc[k] && res.chan_done);
    }
    sp2_ovf_on = 0;
    CHECK(p->rc[3].rnd.b[AGX_RB_PMB].pa & SP2_OVF);
    CHECK(!(p->rc[2].rnd.b[AGX_RB_PMB].pa & SP2_OVF));
    for (unsigned swap = 0; swap < 3; swap++) {
        struct agx_gpu_rctx_pool *n = &pools[(swap + 1) & 1];

        /* eight processes went away earlier in the boot: their slots are parked (released), the other 23 are live at the stop */
        for (unsigned k = 3; k <= 10; k++)
            CHECK_EQ(agx_gpu_rctx_pool_release(&g, p, &p->rc[k]), AGX_OK);
        CHECK_EQ(agx_gpu_rctx_pool_live(p), 23u);
        log_reset();
        CHECK_EQ(agx_gpu_rctx_pool_park_all(&g, p), 0u);
        CHECK_EQ(sp2_bits(p->stop_live), 23u);
        CHECK_EQ(agx_desc_rctx_reserve(&g, p, &xpa), AGX_OK);
        CHECK(!(xpa & SP2_OVF));
        memset(&d, 0, sizeof d);
        d.pool_pa = 0;
        d.pool_high = d.pool_used = d.pool_bytes = SP2_OVF;
        if (swap == 0) {
            /* the 173 behaviour: without the recorded address only the slots inside the pool are carried */
            f.os.adopt_kept_va = NULL;
            CHECK_EQ(agx_desc_capture_rctx(&d, &g, p, &xpa), 3u);
            CHECK(strstr(logtext, "render slot 3: its OUT buffer at pa") != NULL && strstr(logtext, "is outside the descriptor's pool") != NULL);
            f.os.adopt_kept_va = sp2_kept_va;
        }
        nr = agx_desc_capture_rctx(&d, &g, p, &xpa);
        CHECK_EQ(nr, 31u);
        CHECK_EQ(sp2_bits(p->carried), 31u);
        CHECK_EQ(sp2_bits(p->carried & ~p->stop_live), 8u); /* carried free */
        printf("  swap %u: carried live %u, carried free %u", swap + 1, sp2_bits(p->carried & p->stop_live), sp2_bits(p->carried & ~p->stop_live));
        /* the next instance */
        for (unsigned k = 0; k < AGX_GPU_UCTX_N; k++)
            g.uctx[k] = (struct agx_ksm_uctx){0};
        agx_gpu_rctx_pool_init(n);
        (void)agx_gpu_rctx_pool_set_limit(n, 31);
        log_reset();
        CHECK_EQ(agx_attach_adopt_rctx(&d, &g, n, &dropped), AGX_OK);
        CHECK_EQ(dropped, 0u);
        CHECK(strstr(logtext, "render slots: 31 adopted (28 of them through kept blocks outside the pool), 0 dropped") != NULL);
        q = agx_gpu_rctx_pool_quarantine_stale(&g, n);
        CHECK_EQ(q, 0u);
        printf(", adopted 31, quarantined %u\n", q);
        /* 31 contexts: every one reuses a carried slot, none registers a queue pair */
        regs_before = sp_dm_writes();
        for (unsigned k = 0; k < 31; k++) {
            CHECK_EQ(agx_gpu_rctx_pool_acquire(&g, n, NULL, 20, &drv, &rc, &res), AGX_OK);
            CHECK(rc == &n->rc[k] && !res.chan_done);
        }
        CHECK_EQ(sp_dm_writes(), regs_before);
        CHECK_EQ(agx_gpu_rctx_pool_live(n), 31u);
        CHECK(n->rc[3].rnd.b[AGX_RB_PMB].va == p->rc[3].rnd.b[AGX_RB_PMB].va); /* the same kept block */
        CHECK(strstr(logtext, "quarantined") == NULL && strstr(logtext, "limit of") == NULL);
        p = n;
    }
    script = SCRIPT_NONE;
    f.os.alloc_coherent = sp2_alloc_orig;
    f.os.adopt_coherent = NULL;
    f.os.coherent_pa = NULL;
    f.os.adopt_kept = NULL;
    f.os.adopt_kept_va = NULL;
    g.dev.winram_top = wr_dev;
    g.dev.uat->winram_top = wr_uat;
    for (unsigned k = 0; k < AGX_GPU_UCTX_N; k++)
        g.uctx[k].ready = 0;
    unmap_slot_windows(31);
}

/* ---- POOLLEAK.md: what the reserved pool holds across context cycles, a park / adopt (the in-place swap) and a replay ---- */
static void pl_boot(uint64_t *wr_dev, uint64_t *wr_uat)
{
    booted = 0;
    ensure_boot();
    g.ksm.gen_layout = 1;
    g.compl_mode = 0;
    f.on_wake = NULL;
    *wr_dev = g.dev.winram_top;
    *wr_uat = g.dev.uat->winram_top;
    unmap_slot_windows(31);
    for (unsigned k = 0; k < AGX_GPU_UCTX_N; k++)
        g.uctx[k] = (struct agx_ksm_uctx){0};
    g.dev.winram_top = 0;
    g.dev.uat->winram_top = 0;
    f.os.adopt_coherent = sp_adopt;
    f.os.coherent_pa = sp_cpa;
    f.on_udelay = light_udelay;
}

static void pl_unboot(uint64_t wr_dev, uint64_t wr_uat)
{
    script = SCRIPT_NONE;
    f.os.adopt_coherent = NULL;
    f.os.coherent_pa = NULL;
    f.pool_room_on = 0;
    g.dev.winram_top = wr_dev;
    g.dev.uat->winram_top = wr_uat;
    for (unsigned k = 0; k < AGX_GPU_UCTX_N; k++)
        g.uctx[k].ready = 0;
    unmap_slot_windows(31);
}

TEST(poolleak_context_create_destroy_cycles_return_the_pool_to_its_baseline_a_parked_slot_is_reused_not_made_again) {
    static struct agx_gpu_rctx_pool p;
    const struct agx_gpu_render_policy drv = agx_gpu_render_policy_driver();
    struct agx_gpu_rctx *rc = NULL;
    struct agx_gpu_rctx_res res;
    struct agx_gpu_pool_use u;
    uint64_t wr_dev, wr_uat, base_bytes;
    unsigned base_allocs;

    pl_boot(&wr_dev, &wr_uat);
    CHECK_EQ(boot_st, AGX_OK);
    script = SCRIPT_RENDER_Q;
    agx_gpu_rctx_pool_init(&p);
    (void)agx_gpu_rctx_pool_set_limit(&p, 31);
    /* the first context makes slot 0 (its buffers come from the pool); its release parks the slot, which keeps them for the next owner: that state is the baseline */
    CHECK_EQ(agx_gpu_rctx_pool_acquire(&g, &p, NULL, 20, &drv, &rc, &res), AGX_OK);
    CHECK(rc == &p.rc[0]);
    CHECK_EQ(agx_gpu_rctx_pool_release(&g, &p, rc), AGX_OK);
    CHECK_EQ(p.state[0], (unsigned)AGX_RSLOT_PARKED);
    base_bytes = f.live_bytes;
    base_allocs = f.live_allocs;
    CHECK(base_bytes != 0);
    agx_gpu_rctx_pool_use(&g, &p, &u);
    CHECK_EQ(u.live, 0u);
    CHECK_EQ(u.parked, 1u);
    CHECK(u.slot_bytes >= 8u << 20); /* the slot's heap and buffers: what a refused CreateContext names */
    for (unsigned n = 0; n < 24; n++) {
        CHECK_EQ(agx_gpu_rctx_pool_acquire(&g, &p, NULL, 20, &drv, &rc, &res), AGX_OK);
        CHECK(rc == &p.rc[0] && !res.alloc_done); /* reused: nothing allocated */
        CHECK_EQ(agx_gpu_rctx_pool_live(&p), 1u);
        CHECK_EQ(agx_gpu_rctx_pool_release(&g, &p, rc), AGX_OK);
        CHECK_EQ(f.live_bytes, base_bytes);
        CHECK_EQ(f.live_allocs, base_allocs);
    }
    pl_unboot(wr_dev, wr_uat);
}

/* ---- DWMCHAIN (ChainLate): an instance without chain slots (adopted at the attach, or made while ChainPasses was off) gets them when it is handed out again ---- */
TEST(dwmchain_chainlate_gives_a_parked_instance_without_slots_its_chain_slots_at_the_next_hand_out_capped_once_and_only_when_asked) {
    static struct agx_gpu_rctx_pool p;
    const struct agx_gpu_render_policy drv = agx_gpu_render_policy_driver();
    struct agx_gpu_rctx *rc = NULL;
    struct agx_gpu_rctx_res res;
    uint64_t wr_dev, wr_uat;

    pl_boot(&wr_dev, &wr_uat);
    CHECK_EQ(boot_st, AGX_OK);
    script = SCRIPT_RENDER_Q;
    agx_gpu_rctx_pool_init(&p);
    (void)agx_gpu_rctx_pool_set_limit(&p, 31);
    g.chain_passes = 0;
    g.chain_late = 0;
    g.chain_late_ok = g.chain_late_refused = 0;
    /* an instance made with ChainPasses off: no slots (what every adopted instance looks like) */
    CHECK_EQ(agx_gpu_rctx_pool_acquire(&g, &p, NULL, 20, &drv, &rc, &res), AGX_OK);
    CHECK(rc == &p.rc[0]);
    CHECK_EQ(rc->rnd.chain.n, 0u);
    CHECK_EQ(agx_gpu_rctx_pool_release(&g, &p, rc), AGX_OK);
    /* ChainPasses on, ChainLate off (the default): handed out again exactly as before, still no slots */
    g.chain_passes = 3;
    log_reset();
    CHECK_EQ(agx_gpu_rctx_pool_acquire(&g, &p, NULL, 20, &drv, &rc, &res), AGX_OK);
    CHECK(rc == &p.rc[0] && !res.alloc_done);
    CHECK_EQ(rc->rnd.chain.n, 0u);
    CHECK(!rc->rnd.chain.late_tried);
    CHECK_EQ(g.chain_late_ok + g.chain_late_refused, 0u);
    CHECK(strstr(logtext, "late slots") == NULL);
    CHECK_EQ(agx_gpu_rctx_pool_release(&g, &p, rc), AGX_OK);
    /* ChainLate on but ChainPasses off: nothing to give */
    g.chain_late = 1;
    g.chain_passes = 0;
    CHECK_EQ(agx_gpu_rctx_pool_acquire(&g, &p, NULL, 20, &drv, &rc, &res), AGX_OK);
    CHECK_EQ(rc->rnd.chain.n, 0u);
    CHECK(!rc->rnd.chain.late_tried);
    CHECK_EQ(agx_gpu_rctx_pool_release(&g, &p, rc), AGX_OK);
    /* both on: the slots come with the hand-out, the RTM of the extra ones capped at the 512 KiB default */
    g.chain_passes = 3;
    g.chain_rtm_cap_kib = 0;
    g.uma_bind = 1; /* DWMCHAIN review: the late bind's records carry the UMABIND words as agx_rnd_chan_setup's do (the hand-out's cfg is rebuilt without them) */
    log_reset();
    CHECK_EQ(agx_gpu_rctx_pool_acquire(&g, &p, NULL, 20, &drv, &rc, &res), AGX_OK);
    g.uma_bind = 0;
    CHECK(rc == &p.rc[0] && !res.alloc_done);
    CHECK_EQ(rc->rnd.chain.n, 3u);
    for (unsigned ch = 0; ch < 2; ch++) { /* both channels got slot 1's record, +0x36 = slot 1's own pool state */
        const uint8_t *cf = (const uint8_t *)rc->rnd.b[ch ? AGX_RB_CH_3D : AGX_RB_CH_TA].va + AGX_RND_SLOT_CFG_OFF;
        uint64_t w36;

        memcpy(&w36, cf + 0x36, 8);
        CHECK_EQ(w36, rc->rnd.chain.s[1].b[2].fwva + AGX_RND_PM_UMAST);
    }
    CHECK(rc->rnd.chain.late_tried);
    CHECK_EQ(g.chain_late_ok, 1u);
    CHECK_EQ(g.chain_late_refused, 0u);
    CHECK_EQ(rc->rnd.chain.rtm_cap, (uint64_t)AGX_RND_CHAIN_LATE_RTM_KIB << 10);
    CHECK_EQ(rc->rnd.chain.s[1].b[4].bytes, (uint64_t)AGX_RND_CHAIN_LATE_RTM_KIB << 10);
    CHECK(rc->rnd.b[AGX_RB_RTM].bytes > (uint64_t)AGX_RND_CHAIN_LATE_RTM_KIB << 10);    /* slot 0 keeps the instance's own RTM */
    CHECK_EQ(rc->rnd.chain.s[1].b[0].bytes, rc->rnd.b[AGX_RB_TA].bytes);
    CHECK_EQ(rc->rnd.chain.s[0].hwid, (uint32_t)(1u + rc->slot));                        /* slot 0 keeps the instance's HW-buffer ID, the extra ones come from the instance's range */
    CHECK_EQ(rc->rnd.chain.s[1].hwid, agx_rnd_chain_id_extra0(rc->slot));
    CHECK(strstr(logtext, "late slots for instance 0 (ChainLate): 3 slots") != NULL);
    CHECK(rc->parked == 0 && rc->ready == 1);                                           /* and it is a live, ready instance */
    CHECK_EQ(rc->rnd.chain.unbound, 0u);                                                 /* the firmware was told the slots' HW-buffer IDs (record 0xf, rnd_chan_bind_slots) before it was ready */
    CHECK(strstr(logtext, "late slots of instance 0 bound") != NULL);
    CHECK_EQ(agx_gpu_rctx_pool_release(&g, &p, rc), AGX_OK);
    /* one try per instance, and it keeps its slots over the next hand-outs: no second allocation */
    log_reset();
    CHECK_EQ(agx_gpu_rctx_pool_acquire(&g, &p, NULL, 20, &drv, &rc, &res), AGX_OK);
    CHECK_EQ(rc->rnd.chain.n, 3u);
    CHECK_EQ(g.chain_late_ok, 1u);
    CHECK(strstr(logtext, "late slots") == NULL);
    CHECK_EQ(agx_gpu_rctx_pool_release(&g, &p, rc), AGX_OK);
    /* the firmware does not consume the bind entries (a dead queue): the bind times out, the slots are dropped (chain.n 0), the hand-out still succeeds and the instance runs serially; counted once */
    rc->rnd.chain.n = rc->rnd.chain.cur = 0;
    rc->rnd.chain.late_tried = 0;
    g.chain_late_ok = 0;
    script = SCRIPT_NONE;
    log_reset();
    CHECK_EQ(agx_gpu_rctx_pool_acquire(&g, &p, NULL, 20, &drv, &rc, &res), AGX_OK);
    CHECK_EQ(rc->rnd.chain.n, 0u);
    CHECK_EQ(rc->rnd.chain.unbound, 0u);
    CHECK(rc->rnd.chain.late_tried);
    CHECK_EQ(g.chain_late_ok, 0u);
    CHECK_EQ(g.chain_late_refused, 1u);
    CHECK(strstr(logtext, "could not be bound") != NULL);
    CHECK(rc->ready == 1 && rc->parked == 0);
    script = SCRIPT_RENDER_Q;                                                            /* the ring entries the dead queue left are consumed again */
    chan_done(g.chans.ring[AGX_CHAN_RING_DM(AGX_DM_TA, 0)].hdr, (volatile uint32_t *)rc->rnd.b[AGX_RB_CH_TA].va);
    chan_done(g.chans.ring[AGX_CHAN_RING_DM(AGX_DM_3D, 0)].hdr, (volatile uint32_t *)rc->rnd.b[AGX_RB_CH_3D].va);
    CHECK_EQ(agx_gpu_rctx_pool_release(&g, &p, rc), AGX_OK);
    /* DWMCHAIN review: an instance whose queue registration never completed (queues 0) is not given usable slots: fail closed, the slots are dropped, never used unbound */
    rc->rnd.chain.n = rc->rnd.chain.cur = 0;
    rc->rnd.chain.late_tried = 0;
    rc->rnd.queues = 0;
    g.chain_late_ok = g.chain_late_refused = 0;
    log_reset();
    CHECK_EQ(agx_gpu_rctx_pool_acquire(&g, &p, NULL, 20, &drv, &rc, &res), AGX_OK);
    CHECK_EQ(rc->rnd.chain.n, 0u);
    CHECK_EQ(rc->rnd.chain.unbound, 0u);
    CHECK_EQ(g.chain_late_ok, 0u);
    CHECK_EQ(g.chain_late_refused, 1u);
    CHECK(strstr(logtext, "could not be bound") != NULL);
    rc->rnd.queues = 1;
    CHECK_EQ(agx_gpu_rctx_pool_release(&g, &p, rc), AGX_OK);
    g.chain_late = 0;
    g.chain_passes = 0;
    g.chain_late_ok = g.chain_late_refused = 0;
    script = SCRIPT_NONE;
}

/* CHAIN2: the firmware keeps its per-HW-buffer-ID PB table across the driver images of one boot, and asserts "PBState must be unbind, before being rebound to different PB state" when record 0xf names an
 * ID that is bound already with another S1 (DWMCHAIN-HW runs 1 and B). This model reads record 0xf of every extra slot out of the channel page, as the firmware would, and keeps the table. */
struct chain2_fw {
    uint64_t s1[AGX_RND_CHAIN_ID_MAX + 1u], tag[AGX_RND_CHAIN_ID_MAX + 1u];
    uint32_t ctx[AGX_RND_CHAIN_ID_MAX + 1u];
    unsigned asserts; /* RE-ANSWER-CHAIN2 Q1: the ID is bound and the tag EQUALS the stored one and S1 or ctx differs */
    unsigned binds, rebinds;
    uint64_t last_tag; /* newest tag seen */
    unsigned not_increasing; /* a NEW binding (other S1 / ctx) whose tag is not above every earlier one */
};

static void chain2_fw_read(struct chain2_fw *fw, const struct agx_gpu_rctx *rc)
{
    for (unsigned s = 1; s < rc->rnd.chain.n; s++) {
        const uint8_t *cf = (const uint8_t *)rc->rnd.b[AGX_RB_CH_TA].va + AGX_RND_SLOT_CFG_OFF + 0x100u * (s - 1u);
        uint64_t s1, tag;
        uint32_t id, ctx;

        memcpy(&s1, cf + 0x6e, 8);
        memcpy(&tag, cf + 0x76, 8);
        memcpy(&id, cf + 0x7e, 4);
        memcpy(&ctx, cf + 0x32, 4);
        if (id > AGX_RND_CHAIN_ID_MAX)
            continue;
        fw->binds++;
        if (fw->s1[id] != 0 && tag == fw->tag[id] && (fw->s1[id] != s1 || fw->ctx[id] != ctx))
            fw->asserts++;
        if (fw->s1[id] != 0 && (fw->s1[id] != s1 || fw->ctx[id] != ctx)) {
            fw->rebinds++;
            if (tag <= fw->last_tag)
                fw->not_increasing++;
        }
        if (tag > fw->last_tag)
            fw->last_tag = tag;
        fw->s1[id] = s1;
        fw->tag[id] = tag;
        fw->ctx[id] = ctx;
    }
}

TEST(chain3_an_instance_bound_by_one_driver_image_is_bound_again_by_the_next_image_with_a_fresh_tag_and_the_tags_grow_across_the_reload) {
    static struct agx_gpu_rctx_pool pa, pb;
    static struct agx_desc d;
    static struct chain2_fw fw;
    const struct agx_gpu_render_policy drv = agx_gpu_render_policy_driver();
    struct agx_gpu_rctx *rc = NULL, *rc1 = NULL;
    struct agx_gpu_rctx_res res;
    uint64_t wr_dev, wr_uat, xpa = 0, base;
    unsigned dropped = 9, n1, binds_before;
    uint64_t tag1;

    pl_boot(&wr_dev, &wr_uat);
    CHECK_EQ(boot_st, AGX_OK);
    script = SCRIPT_RENDER_Q;
    memset(&fw, 0, sizeof fw);
    g.chain_late = 0;
    g.chain_passes = 3;
    g.chain_rtm_cap_kib = 512; /* the slots must fit the fixed stride (ChainLate caps at 512 by default) */
    f.clock_on = 1;
    f.clock_ticks = 5000;
    /* image 1: ChainPasses on at the create, the slots are made and bound by agx_rnd_chan_setup */
    agx_gpu_rctx_pool_init(&pa);
    (void)agx_gpu_rctx_pool_set_limit(&pa, 31);
    log_reset();
    CHECK_EQ(agx_gpu_rctx_pool_acquire(&g, &pa, NULL, 20, &drv, &rc, &res), AGX_OK);
    CHECK_EQ(rc->slot, 0u);
    n1 = rc->rnd.chain.n;
    CHECK_EQ(n1, 3u);
    chain2_fw_read(&fw, rc);
    CHECK_EQ(fw.binds, n1 - 1u);
    CHECK_EQ(fw.asserts, 0u);
    base = agx_rnd_chain_fw_base(agx_rnd_chain_id_extra0(0));
    CHECK(base != 0);
    CHECK_EQ(rc->rnd.chain.fw_resv, base);                       /* the slots live in the instance's fixed range, not at the mm's first fit */
    CHECK(strstr(logtext, "fixed at") != NULL);
    for (unsigned s = 1; s < n1; s++) {
        const uint64_t s1 = rc->rnd.chain.s[s].b[2].fwva + AGX_RND_PM_S1;

        CHECK(s1 >= base && s1 < base + AGX_RND_CHAIN_FW_INST_BYTES);
        CHECK_EQ(fw.s1[rc->rnd.chain.s[s].hwid], s1);
    }
    CHECK_EQ(agx_gpu_rctx_pool_release(&g, &pa, rc), AGX_OK);
    /* the stop and the swap: park, capture, the next image adopts the instance (the descriptor carries no slot records: chain.n 0) and the mm extents (carried: not recorded by the new image) */
    CHECK_EQ(agx_gpu_rctx_pool_park_all(&g, &pa), 0u);
    CHECK_EQ(agx_desc_rctx_reserve(&g, &pa, &xpa), AGX_OK);
    memset(&d, 0, sizeof d);
    d.pool_pa = 0;
    d.pool_high = d.pool_used = d.pool_bytes = UINT64_MAX >> 1;
    CHECK_EQ(agx_desc_capture_rctx(&d, &g, &pa, &xpa), 1u);
    for (unsigned k = 0; k < AGX_GPU_UCTX_N; k++)
        g.uctx[k] = (struct agx_ksm_uctx){0};
    for (unsigned i = 0; i < g.mm.n; i++)
        g.mm.ext[i].live = 0; /* what agx_attach_adopt does with the carried extent table */
    agx_gpu_rctx_pool_init(&pb);
    (void)agx_gpu_rctx_pool_set_limit(&pb, 31);
    CHECK_EQ(agx_attach_adopt_rctx(&d, &g, &pb, &dropped), AGX_OK);
    CHECK_EQ(dropped, 0u);
    CHECK_EQ(pb.rc[0].rnd.chain.n, 0u);
    /* CHAIN3: image 2 is a new driver image: its static state (tag counter, per-ID tags) is gone, the clock has moved on. ChainLate on the adopted instance 0 takes the first fit (its fixed range is the stale one)
     * and binds the same IDs to a NEW S1 with a FRESH tag: no assert in the firmware model, and the tags are strictly above every tag image 1 used */
    memset(&g.dev.pb_tag, 0, sizeof g.dev.pb_tag);
    g.dev.pb_tag_last = 0;
    f.clock_ticks += 1000000u;
    g.chain_late = 1;
    g.chain_late_ok = g.chain_late_refused = 0;
    log_reset();
    tag1 = fw.last_tag;
    CHECK(tag1 > 1);
    CHECK_EQ(agx_gpu_rctx_pool_acquire(&g, &pb, NULL, 20, &drv, &rc, &res), AGX_OK);
    CHECK(rc->rnd.chain.n >= 2u);
    chain2_fw_read(&fw, rc);
    CHECK_EQ(fw.asserts, 0u);
    CHECK_EQ(fw.rebinds, rc->rnd.chain.n - 1u);                    /* the same IDs, another S1 */
    CHECK_EQ(fw.not_increasing, 0u);
    CHECK(fw.last_tag > tag1);
    CHECK_EQ(g.chain_late_ok, 1u);
    CHECK_EQ(g.chain_late_refused, 0u);
    CHECK(strstr(logtext, "made by an earlier driver image") != NULL);
    CHECK(strstr(logtext, "late slots of instance 0 bound") != NULL);
    CHECK(rc->ready == 1 && rc->parked == 0);
    CHECK_EQ(rc->rnd.chain.unbound, 0u);
    binds_before = fw.binds;
    CHECK_EQ(agx_gpu_rctx_pool_release(&g, &pb, rc), AGX_OK);
    /* an instance no earlier image gave slots (slot 1 here: made in image 2) is still chained: its range is free */
    g.chain_late = 0;
    log_reset();
    CHECK_EQ(agx_gpu_rctx_pool_acquire(&g, &pb, NULL, 20, &drv, &rc1, &res), AGX_OK); /* slot 0 again (parked first) */
    CHECK(rc1 == &pb.rc[0]);
    CHECK_EQ(agx_gpu_rctx_pool_acquire(&g, &pb, NULL, 20, &drv, &rc, &res), AGX_OK);  /* a new instance: create with ChainPasses 3 */
    CHECK(rc == &pb.rc[1]);
    CHECK_EQ(rc->rnd.chain.n, 3u);
    CHECK_EQ(rc->rnd.chain.fw_resv, agx_rnd_chain_fw_base(agx_rnd_chain_id_extra0(1)));
    chain2_fw_read(&fw, rc);
    CHECK_EQ(fw.asserts, 0u);
    CHECK_EQ(fw.binds, binds_before + (rc->rnd.chain.n - 1u));
    CHECK_EQ(agx_gpu_rctx_pool_release(&g, &pb, rc), AGX_OK);
    CHECK_EQ(agx_gpu_rctx_pool_release(&g, &pb, rc1), AGX_OK);
    g.chain_late = 0;
    g.chain_passes = 0;
    g.chain_rtm_cap_kib = 0;
    g.chain_late_ok = g.chain_late_refused = 0;
    script = SCRIPT_NONE;
    pl_unboot(wr_dev, wr_uat);
}

/* CHAIN3 review (R8): PbTag 1 (registry, dev->pb_tag_fixed) gives the record 0xf bytes of trunk exactly; the auto default differs from them only in the tag (+0x76), every tag is a fresh one (> 1, distinct,
 * increasing), a re-registration of the same {S1, ctx} keeps it; an ID past the firmware table is never sent; a second context binding an ID that another context of this image holds is logged (RE F4) */
static uint64_t chain3_rec_hash(const struct agx_gpu_rctx *rc, uint64_t h, int mask_tag)
{
    for (unsigned i = 0; i < 2; i++) {
        uint8_t pg[AGX_UAT_PAGE];

        memcpy(pg, rc->rnd.b[i ? AGX_RB_CH_3D : AGX_RB_CH_TA].va, sizeof pg);
        if (mask_tag && i == 0) { /* what trunk wrote there: the constant 1 */
            const uint64_t one = 1;

            memcpy(pg + AGX_KSM_PG_CFG + 0x76, &one, 8);
        }
        for (size_t k = 0; k < sizeof pg; k++)
            h = (h ^ pg[k]) * 0x100000001b3ull;
    }
    return h;
}

static uint64_t chain3_tag_of(const struct agx_gpu_rctx *rc)
{
    uint64_t t;

    memcpy(&t, (const uint8_t *)rc->rnd.b[AGX_RB_CH_TA].va + AGX_KSM_PG_CFG + 0x76, 8);
    return t;
}

#define CHAIN3_TRUNK_RECORD_PAGES 0x1f45f6e22f259a54ull /* chain3_ref_trunk_record_bytes on trunk 81b37dcf9 (the same body without PbTag; run alone and inside the whole group: same value) */

TEST(chain3_pbtag_1_writes_the_trunk_record_bytes_and_the_auto_default_differs_only_in_a_fresh_tag) {
    static struct agx_gpu_rctx_pool p;
    const struct agx_gpu_render_policy drv = agx_gpu_render_policy_driver();
    struct agx_gpu_rctx *rc0 = NULL, *rc1 = NULL;
    struct agx_gpu_rctx_res res;
    uint64_t wr_dev, wr_uat, h, t0, t1;

    for (unsigned pass = 0; pass < 2; pass++) { /* pass 0: PbTag 1 (rollback), pass 1: the default (auto) */
        pl_boot(&wr_dev, &wr_uat);
        CHECK_EQ(boot_st, AGX_OK);
        script = SCRIPT_RENDER_Q;
        g.chain_passes = 0;
        g.chain_late = 0;
        g.dev.pb_tag_fixed = pass == 0 ? 1u : 0u;
        memset(&g.dev.pb_tag, 0, sizeof g.dev.pb_tag);
        g.dev.pb_tag_last = 0;
        f.clock_on = 1;
        f.clock_ticks = 24000000u;
        agx_gpu_rctx_pool_init(&p);
        (void)agx_gpu_rctx_pool_set_limit(&p, 31);
        log_reset();
        CHECK_EQ(agx_gpu_rctx_pool_acquire(&g, &p, NULL, 20, &drv, &rc0, &res), AGX_OK);
        CHECK_EQ(agx_gpu_rctx_pool_acquire(&g, &p, NULL, 20, &drv, &rc1, &res), AGX_OK);
        h = chain3_rec_hash(rc1, chain3_rec_hash(rc0, 0xcbf29ce484222325ull, pass), pass);
        printf("  pass %u (%s): record pages FNV-1a %016llx (tag mask %u)\n", pass, pass ? "auto" : "PbTag 1", (unsigned long long)h, pass);
        CHECK_EQ(h, CHAIN3_TRUNK_RECORD_PAGES);
        t0 = chain3_tag_of(rc0);
        t1 = chain3_tag_of(rc1);
        if (pass == 0) {
            CHECK_EQ(t0, 1ull);
            CHECK_EQ(t1, 1ull);
            CHECK(strstr(logtext, "tag 0x1 (fixed)") != NULL);
            CHECK(chain3_rec_hash(rc1, chain3_rec_hash(rc0, 0xcbf29ce484222325ull, 0), 0) == CHAIN3_TRUNK_RECORD_PAGES);
        } else {
            CHECK(t0 > 1 && t1 > t0);                                  /* fresh, distinct, increasing */
            CHECK(chain3_rec_hash(rc1, chain3_rec_hash(rc0, 0xcbf29ce484222325ull, 0), 0) != CHAIN3_TRUNK_RECORD_PAGES);
            CHECK(strstr(logtext, "(fixed)") == NULL);
            CHECK_EQ(g.dev.pb_tag[1].tag, t0);                         /* slot 0's ID 1 + slot */
            CHECK_EQ(g.dev.pb_tag[2].tag, t1);
            /* a re-registration of the same {S1, ctx} keeps the tag (the firmware's "same binding" path); a dead timer still gives a new, larger one for a new S1 */
            CHECK_EQ(agx_rnd_chan_setup(&g.dev, &g.chans, &g.ksm, &rc0->rnd), AGX_OK);
            CHECK_EQ(chain3_tag_of(rc0), t0);
            f.clock_on = 0;
            g.dev.pb_tag[1].s1 ^= 0x4000u;                             /* as if the ID had been bound to another S1 since */
            CHECK_EQ(agx_rnd_chan_setup(&g.dev, &g.chans, &g.ksm, &rc0->rnd), AGX_OK);
            CHECK(chain3_tag_of(rc0) > t1);
            CHECK_EQ(chain3_tag_of(rc0), t1 + 1u);                     /* last + 1 */
            f.clock_on = 1;
            /* RE F4: context 1's instance binding ID 2 (context 2's) is logged */
            {
                const uint64_t pm = rc0->rnd.cfg.v[AGX_RK_PM_PAGES];

                log_reset();
                rc0->rnd.cfg.v[AGX_RK_PM_PAGES] = 2;
                CHECK_EQ(agx_rnd_chan_setup(&g.dev, &g.chans, &g.ksm, &rc0->rnd), AGX_OK);
                CHECK(strstr(logtext, "a second live owner of the ID") != NULL);
                /* an ID past the firmware's table is never sent */
                log_reset();
                rc0->rnd.cfg.v[AGX_RK_PM_PAGES] = AGX_RND_CHAIN_ID_MAX + 1u;
                CHECK_EQ(agx_rnd_chan_setup(&g.dev, &g.chans, &g.ksm, &rc0->rnd), AGX_EINVAL);
                CHECK(strstr(logtext, "past the firmware's table") != NULL);
                rc0->rnd.cfg.v[AGX_RK_PM_PAGES] = pm;
                rc0->rnd.queues = 1;
            }
        }
        CHECK_EQ(agx_gpu_rctx_pool_release(&g, &p, rc1), AGX_OK);
        CHECK_EQ(agx_gpu_rctx_pool_release(&g, &p, rc0), AGX_OK);
        g.dev.pb_tag_fixed = 0;
        f.clock_on = 0;
        f.clock_ticks = 0;
        script = SCRIPT_NONE;
        pl_unboot(wr_dev, wr_uat);
    }
}

TEST(chain3_pbtag_registry_value_and_startdevice_copy_are_wired_default_auto) {
    static char src[4u << 20];
    FILE *fp = fopen(AGX_CORE_DIR "/../wddm/agx_wddm.c", "rb");
    size_t n = fp ? fread(src, 1, sizeof src - 1, fp) : 0;

    if (fp)
        fclose(fp);
    src[n] = 0;
    CHECK(n > 0);
    CHECK(strstr(src, "a->g.dev.pb_tag_fixed = (uint32_t)a->prm.pb_tag;") != NULL);
    fp = fopen(AGX_CORE_DIR "/../wddm/agx_wddm_aux.c", "rb");
    n = fp ? fread(src, 1, sizeof src - 1, fp) : 0;
    if (fp)
        fclose(fp);
    src[n] = 0;
    CHECK(strstr(src, "{L\"PbTag\", offsetof(struct agx_params, pb_tag)}") != NULL);
    CHECK(strstr(src, "p->pb_tag = 0; /* CHAIN3: auto") != NULL);
    CHECK_EQ(agx_rnd_knob_default(AGX_RK_PB_TAG), 0ull);
}

TEST(chain2_a_range_another_live_extent_holds_falls_back_to_the_first_fit_with_a_log_and_the_range_helpers_refuse_overlaps) {
    static struct agx_gpu_rctx_pool pa;
    const struct agx_gpu_render_policy drv = agx_gpu_render_policy_driver();
    struct agx_gpu_rctx *rc = NULL;
    struct agx_gpu_rctx_res res;
    uint64_t wr_dev, wr_uat, base, v = 0;
    bool stale = 1;

    pl_boot(&wr_dev, &wr_uat);
    CHECK_EQ(boot_st, AGX_OK);
    script = SCRIPT_RENDER_Q;
    g.chain_late = 0;
    g.chain_passes = 3;
    g.chain_rtm_cap_kib = 512;
    base = agx_rnd_chain_fw_base(agx_rnd_chain_id_extra0(0));
    /* the mm API: an overlap is refused (stale only for an extent that starts there and is not this image's) */
    CHECK_EQ(agx_mm_reserve_at(&g.mm, AGX_MM_BAND_FW9, base, AGX_RND_CHAIN_FW_INST_BYTES, AGX_MM_OWNER_KSM, &stale), AGX_OK);
    CHECK(!stale);
    CHECK_EQ(agx_mm_reserve_at(&g.mm, AGX_MM_BAND_FW9, base, AGX_RND_CHAIN_FW_INST_BYTES, AGX_MM_OWNER_KSM, &stale), AGX_EAGAIN);
    CHECK(!stale);                                                 /* recorded by this image: a collision, not a stale range */
    CHECK_EQ(agx_mm_reserve_at(&g.mm, AGX_MM_BAND_FW9, base + AGX_RND_CHAIN_FW_STRIDE, AGX_RND_CHAIN_FW_STRIDE, AGX_MM_OWNER_KSM, &stale), AGX_EAGAIN);
    CHECK(!stale);
    for (unsigned i = 0; i < g.mm.n; i++)
        if (g.mm.ext[i].va == base)
            g.mm.ext[i].live = 0;
    CHECK_EQ(agx_mm_reserve_at(&g.mm, AGX_MM_BAND_FW9, base, AGX_RND_CHAIN_FW_INST_BYTES, AGX_MM_OWNER_KSM, &stale), AGX_EAGAIN);
    CHECK(stale);                                                  /* an adopted extent at exactly that VA */
    CHECK_EQ(agx_mm_reserve_at(&g.mm, AGX_MM_BAND_FW9, base + 1, AGX_RND_CHAIN_FW_STRIDE, AGX_MM_OWNER_KSM, &stale), AGX_EINVAL);
    CHECK_EQ(agx_mm_reserve_at(&g.mm, AGX_MM_BAND_FW9, agx_mm_band_base(AGX_MM_BAND_FW9), AGX_RND_CHAIN_FW_STRIDE, AGX_MM_OWNER_KSM, &stale), AGX_EINVAL); /* below the map window */
    for (unsigned i = 0; i < g.mm.n; i++)
        if (g.mm.ext[i].va == base)
            g.mm.ext[i].live = 1;
    /* an instance whose range a live extent of this image holds takes the first fit, says so, and still works (the test rigs that a second owner of one ID range cannot happen in the driver: the device's own instance never chains) */
    agx_gpu_rctx_pool_init(&pa);
    (void)agx_gpu_rctx_pool_set_limit(&pa, 31);
    log_reset();
    CHECK_EQ(agx_gpu_rctx_pool_acquire(&g, &pa, NULL, 20, &drv, &rc, &res), AGX_OK);
    CHECK_EQ(rc->rnd.chain.n, 3u);
    CHECK(rc->rnd.chain.fw_resv != base);
    CHECK(strstr(logtext, "is taken") != NULL);
    CHECK(agx_mm_reserve(&g.mm, AGX_MM_BAND_FW9, 0x4000, AGX_MM_OWNER_KSM, &v) == AGX_OK && v != 0);
    /* an uncapped slot does not fit the fixed stride: first fit, logged */
    CHECK_EQ(agx_gpu_rctx_pool_release(&g, &pa, rc), AGX_OK);
    /* the id start of a non pool range has no fixed range */
    CHECK_EQ(agx_rnd_chain_fw_base(33u), 0ull);
    CHECK_EQ(agx_rnd_chain_fw_base(AGX_RND_CHAIN_ID0 + 7u * 31u), 0ull);
    CHECK(agx_rnd_chain_fw_base(AGX_RND_CHAIN_ID0 + 7u * 30u) != 0ull);
    g.chain_passes = 0;
    g.chain_rtm_cap_kib = 0;
    script = SCRIPT_NONE;
    pl_unboot(wr_dev, wr_uat);
}

TEST(poolleak_a_park_adopt_cycle_leaves_the_pool_at_the_old_images_use_and_a_second_swap_adds_nothing) {
    static struct agx_gpu_rctx_pool pa, pb, pc;
    static struct agx_desc d;
    const struct agx_gpu_render_policy drv = agx_gpu_render_policy_driver();
    struct agx_gpu_rctx *rc = NULL;
    struct agx_gpu_rctx_res res;
    struct agx_gpu_pool_use ua, ub, uc;
    uint64_t wr_dev, wr_uat, xpa = 0, at_stop;
    unsigned dropped = 9, nr;

    pl_boot(&wr_dev, &wr_uat);
    CHECK_EQ(boot_st, AGX_OK);
    script = SCRIPT_RENDER_Q;
    agx_gpu_rctx_pool_init(&pa);
    (void)agx_gpu_rctx_pool_set_limit(&pa, 31);
    for (unsigned k = 0; k < 3; k++)
        CHECK_EQ(agx_gpu_rctx_pool_acquire(&g, &pa, NULL, 20, &drv, &rc, &res), AGX_OK);
    CHECK_EQ(agx_gpu_rctx_pool_release(&g, &pa, &pa.rc[1]), AGX_OK); /* one process left earlier in the boot */
    /* the stop: park every slot, the slot block of the descriptor, the capture */
    CHECK_EQ(agx_gpu_rctx_pool_park_all(&g, &pa), 0u);
    CHECK_EQ(agx_desc_rctx_reserve(&g, &pa, &xpa), AGX_OK);
    at_stop = f.live_bytes;
    memset(&d, 0, sizeof d);
    d.pool_pa = 0;
    d.pool_high = d.pool_used = d.pool_bytes = UINT64_MAX >> 1;
    nr = agx_desc_capture_rctx(&d, &g, &pa, &xpa);
    CHECK_EQ(nr, 3u);
    CHECK_EQ(f.live_bytes, at_stop); /* the capture takes no memory */
    agx_gpu_rctx_pool_use(&g, &pa, &ua);
    CHECK_EQ(ua.parked, 3u);
    /* the next instance (the new image) adopts the slots: the pool holds what the old image held, no byte more */
    for (unsigned k = 0; k < AGX_GPU_UCTX_N; k++)
        g.uctx[k] = (struct agx_ksm_uctx){0};
    agx_gpu_rctx_pool_init(&pb);
    (void)agx_gpu_rctx_pool_set_limit(&pb, 31);
    CHECK_EQ(agx_attach_adopt_rctx(&d, &g, &pb, &dropped), AGX_OK);
    CHECK_EQ(dropped, 0u);
    CHECK_EQ(f.live_bytes, at_stop);
    agx_gpu_rctx_pool_use(&g, &pb, &ub);
    CHECK_EQ(ub.parked, 3u);
    CHECK_EQ(ub.slot_bytes, ua.slot_bytes);
    /* three contexts run on the adopted slots, leave, and the second swap goes the same way */
    for (unsigned k = 0; k < 3; k++) {
        CHECK_EQ(agx_gpu_rctx_pool_acquire(&g, &pb, NULL, 20, &drv, &rc, &res), AGX_OK);
        CHECK(!res.alloc_done);
    }
    CHECK_EQ(f.live_bytes, at_stop);
    CHECK_EQ(agx_gpu_rctx_pool_park_all(&g, &pb), 0u);
    CHECK_EQ(agx_desc_rctx_reserve(&g, &pb, &xpa), AGX_OK);
    CHECK_EQ(f.live_bytes, at_stop); /* the slot block of the first stop is found again, not made twice */
    nr = agx_desc_capture_rctx(&d, &g, &pb, &xpa);
    CHECK_EQ(nr, 3u);
    for (unsigned k = 0; k < AGX_GPU_UCTX_N; k++)
        g.uctx[k] = (struct agx_ksm_uctx){0};
    agx_gpu_rctx_pool_init(&pc);
    (void)agx_gpu_rctx_pool_set_limit(&pc, 31);
    CHECK_EQ(agx_attach_adopt_rctx(&d, &g, &pc, &dropped), AGX_OK);
    agx_gpu_rctx_pool_use(&g, &pc, &uc);
    CHECK_EQ(uc.slot_bytes, ua.slot_bytes);
    CHECK_EQ(f.live_bytes, at_stop);
    pl_unboot(wr_dev, wr_uat);
}

TEST(poolleak_a_replay_block_is_refused_when_it_would_eat_the_table_reserve_and_a_second_container_adds_no_memory) {
    struct agx_gpu_light_render r;
    uint64_t wr_dev, wr_uat, live_bytes;
    unsigned live_allocs;
    size_t n = rpl_synth();

    booted = 0;
    ensure_boot();
    CHECK_EQ(boot_st, AGX_OK);
    wr_dev = g.dev.winram_top;
    wr_uat = g.dev.uat->winram_top;
    g.ksm.ts = 1;
    script = SCRIPT_DM;
    CHECK_EQ(agx_gpu_light_queue_setup(&g, 20), AGX_OK);
    CHECK(g.dm_done);
    CHECK(g.rnd.rpl.arena_va == NULL && !g.rnd.rpl.own.have); /* a fresh boot: no replay block yet */
    script = SCRIPT_RENDER_Q;
    f.pool_room_on = 1;
    f.pool_room = 0; /* the pool is down to the table-page reserve: neither the 6.4 MiB arena nor an own buffer may be taken */
    CHECK(agx_gpu_light_render(&g, rpl_img, n, NULL, 0, 1, 3, &r) != AGX_OK); /* the first call makes the render buffers of the instance; the staging is refused */
    live_bytes = f.live_bytes;
    live_allocs = f.live_allocs;
    log_reset();
    CHECK(agx_gpu_light_render(&g, rpl_img, n, NULL, 0, 1, 3, &r) != AGX_OK);
    CHECK_EQ(f.live_bytes, live_bytes);   /* nothing was taken from the pool for the replay */
    CHECK_EQ(f.live_allocs, live_allocs);
    CHECK(g.rnd.rpl.arena_va == NULL && !g.rnd.rpl.own.have);
    CHECK(strstr(logtext, "POOLLEAK.md") != NULL && strstr(logtext, "would starve CreateContext") != NULL);
    /* room again: the replay stages (the arena, once for the boot) */
    f.pool_room = 64u << 20;
    log_reset();
    (void)agx_gpu_light_render(&g, rpl_img, n, NULL, 0, 1, 3, &r);
    CHECK(g.rnd.rpl.arena_va != NULL || g.rnd.rpl.own.have);
    CHECK(f.live_bytes - live_bytes >= (uint64_t)AGX_RPL_ARENA_BYTES); /* the staging arena is taken now */
    live_bytes = f.live_bytes;
    /* the next container goes into the same block, with no room left at all: no second block, no refusal */
    f.pool_room = 0;
    log_reset();
    (void)agx_gpu_light_render(&g, rpl_img, n, NULL, 0, 2, 3, &r);
    CHECK_EQ(f.live_bytes, live_bytes);
    CHECK(strstr(logtext, "would starve CreateContext") == NULL);
    f.pool_room_on = 0;
    script = SCRIPT_NONE;
    g.dev.winram_top = wr_dev;
    g.dev.uat->winram_top = wr_uat;
}

/* ---- SECS0 (SECPLAN section 8): the user-context mapping policy, reconciled at create, adopt and reuse ---- */
static _Bool secs0_user_leaf(const struct agx_gpu_rctx *rc, unsigned i)
{
    return rc->rnd.b[i].gpu != 0 && agx_uat_leaf_pa(&g.uctx[rc->ctx - 1].uat, rc->rnd.b[i].gpu) == (rc->rnd.b[i].pa & AGX_UAT_PA_MASK);
}

static _Bool secs0_c0_leaf(const struct agx_gpu_rctx *rc, unsigned i)
{
    return rc->rnd.b[i].gpu != 0 && agx_uat_leaf_pa(g.dev.uat, rc->rnd.b[i].gpu) == (rc->rnd.b[i].pa & AGX_UAT_PA_MASK);
}

/* the default policy: exactly today's masks and today's leaves, in every slot */
TEST(secs0_the_default_policy_maps_exactly_todays_set) {
    static struct agx_gpu_rctx_pool pa;
    const struct agx_gpu_render_policy drv = agx_gpu_render_policy_driver();
    struct agx_gpu_rctx *rc = NULL;
    struct agx_gpu_rctx_res res;
    uint64_t wr_dev, wr_uat;
    const uint32_t both = AGX_RND_C0_ONLY | AGX_RND_C0_BOTH;

    pl_boot(&wr_dev, &wr_uat);
    CHECK_EQ(boot_st, AGX_OK);
    script = SCRIPT_RENDER_Q;
    CHECK_EQ(g.render_user_off, 0u);
    CHECK_EQ(g.ksm_user_off, 0u);
    CHECK_EQ(agx_rnd_policy_c0_only(0), (uint32_t)AGX_RND_C0_ONLY);
    agx_gpu_rctx_pool_init(&pa);
    (void)agx_gpu_rctx_pool_set_limit(&pa, 31);
    for (unsigned k = 0; k < 2; k++) {
        CHECK_EQ(agx_gpu_rctx_pool_acquire(&g, &pa, NULL, 20, &drv, &rc, &res), AGX_OK);
        CHECK_EQ(rc->rnd.c0_mask, both);
        CHECK_EQ(rc->rnd.c0_only, (uint32_t)AGX_RND_C0_ONLY);
        for (unsigned i = 0; i < AGX_RB_COUNT; i++) {
            CHECK_EQ(secs0_user_leaf(rc, i), !(AGX_RND_C0_ONLY >> i & 1)); /* a user leaf for everything but the kick queues */
            CHECK_EQ(secs0_c0_leaf(rc, i), (_Bool)((both >> i) & 1));      /* a context-0 leaf for exactly the c0_mask set */
        }
        for (unsigned b = 0; b < AGX_KSM_BUFS; b++) /* the KSM window: ABI SCR Z58 HEAP CS and the mirror-1 set are mapped, as before */
            if (AGX_KSM_USER_OFF_VALID >> b & 1)
                CHECK(agx_uat_leaf_pa(&g.uctx[rc->ctx - 1].uat, g.ksm.b[b].gpu) == (g.ksm.b[b].pa & AGX_UAT_PA_MASK) || g.uctx[rc->ctx - 1].mirror < 1);
    }
    /* a policy bit outside the switchable sets changes nothing */
    CHECK_EQ(agx_rnd_policy_c0_only(0xffffffffu), (uint32_t)(AGX_RND_C0_ONLY | AGX_RND_USER_OFF_VALID)); /* SECDEF: PML / PMB / RTM are not switchable */
    pl_unboot(wr_dev, wr_uat);
}

/* a slot adopted with the old masks ends with no user leaf for the buffers this image's policy removes (the context-0 leaf stays), the others stay; the next reuse follows a policy change both ways */
TEST(secs0_an_adopted_slot_with_the_old_masks_ends_with_no_user_leaf_for_the_removed_buffers) {
    static struct agx_gpu_rctx_pool pa, pb;
    static struct agx_desc d;
    const struct agx_gpu_render_policy drv = agx_gpu_render_policy_driver();
    const uint32_t off = (1u << AGX_RB_CH_TA) | (1u << AGX_RB_CH_3D) | (1u << AGX_RB_TA) | (1u << AGX_RB_3D) | (1u << AGX_RB_PMS);
    struct agx_gpu_rctx *rc = NULL;
    struct agx_gpu_rctx_res res;
    uint64_t wr_dev, wr_uat, xpa = 0;
    unsigned dropped = 9, tlbis;
    const unsigned heap = AGX_KSM_B_HEAP;

    pl_boot(&wr_dev, &wr_uat);
    CHECK_EQ(boot_st, AGX_OK);
    script = SCRIPT_RENDER_Q;
    agx_gpu_rctx_pool_init(&pa);
    (void)agx_gpu_rctx_pool_set_limit(&pa, 31);
    for (unsigned k = 0; k < 2; k++)
        CHECK_EQ(agx_gpu_rctx_pool_acquire(&g, &pa, NULL, 20, &drv, &rc, &res), AGX_OK);
    CHECK_EQ(agx_gpu_rctx_pool_park_all(&g, &pa), 0u);
    CHECK_EQ(agx_desc_rctx_reserve(&g, &pa, &xpa), AGX_OK);
    memset(&d, 0, sizeof d);
    d.pool_pa = 0;
    d.pool_high = d.pool_used = d.pool_bytes = UINT64_MAX >> 1;
    CHECK_EQ(agx_desc_capture_rctx(&d, &g, &pa, &xpa), 2u);
    /* the next image: its policy removes the S3 set and the KSM HEAP page; the adopted slots carry the old masks */
    for (unsigned k = 0; k < AGX_GPU_UCTX_N; k++)
        g.uctx[k] = (struct agx_ksm_uctx){0};
    g.render_user_off = off;
    g.ksm_user_off = 1u << heap;
    agx_gpu_rctx_pool_init(&pb);
    (void)agx_gpu_rctx_pool_set_limit(&pb, 31);
    tlbis = f.tlbis;
    log_reset();
    CHECK_EQ(agx_attach_adopt_rctx(&d, &g, &pb, &dropped), AGX_OK);
    CHECK_EQ(dropped, 0u);
    CHECK(f.tlbis >= tlbis + 2); /* every slot's context was invalidated (CPU TLBI by ASID) */
    CHECK(strstr(logtext, "masks (adopt)") != NULL && strstr(logtext, "reconciled (adopt)") != NULL && strstr(logtext, "VAs [name ctx0-VA user-VA]") != NULL);
    for (unsigned s = 0; s < 2; s++) {
        const struct agx_gpu_rctx *r = &pb.rc[s];

        CHECK_EQ(r->rnd.c0_only, (uint32_t)(AGX_RND_C0_ONLY | off));
        CHECK_EQ(r->rnd.c0_mask, (uint32_t)(AGX_RND_C0_ONLY | AGX_RND_C0_BOTH));
        for (unsigned i = 0; i < AGX_RB_COUNT; i++) {
            if ((AGX_RND_C0_ONLY | off) >> i & 1)
                CHECK(!secs0_user_leaf(r, i)); /* no user leaf: a load from the VA in this context faults */
            else
                CHECK(secs0_user_leaf(r, i));
            if ((AGX_RND_C0_ONLY | AGX_RND_C0_BOTH) >> i & 1)
                CHECK(secs0_c0_leaf(r, i)); /* the context-0 view (the firmware's reader) stays */
        }
        CHECK(agx_uat_leaf_pa(&g.uctx[r->ctx - 1].uat, g.ksm.b[heap].gpu) == 0); /* the KSM HEAP page is gone from the user context */
        CHECK(agx_uat_leaf_pa(&g.uctx[r->ctx - 1].uat, g.ksm.b[AGX_KSM_B_ABI].gpu) != 0); /* its neighbours stay */
    }
    /* a reuse under a smaller policy puts back what it no longer removes (and only that) */
    g.render_user_off = 1u << AGX_RB_PMS;
    g.ksm_user_off = 0;
    CHECK_EQ(agx_gpu_rctx_pool_acquire(&g, &pb, NULL, 20, &drv, &rc, &res), AGX_OK);
    CHECK(!res.alloc_done); /* a parked slot, nothing allocated */
    CHECK_EQ(rc->rnd.c0_only, (uint32_t)(AGX_RND_C0_ONLY | (1u << AGX_RB_PMS)));
    CHECK(!secs0_user_leaf(rc, AGX_RB_PMS) && secs0_user_leaf(rc, AGX_RB_TA) && secs0_user_leaf(rc, AGX_RB_CH_TA));
    CHECK(agx_uat_leaf_pa(&g.uctx[rc->ctx - 1].uat, g.ksm.b[heap].gpu) != 0);
    CHECK(strstr(logtext, "masks (reuse)") != NULL);
    /* and a reuse under the default policy restores today's set */
    g.render_user_off = 0;
    CHECK_EQ(agx_gpu_rctx_pool_release(&g, &pb, rc), AGX_OK);
    CHECK_EQ(agx_gpu_rctx_pool_acquire(&g, &pb, NULL, 20, &drv, &rc, &res), AGX_OK);
    CHECK_EQ(rc->rnd.c0_only, (uint32_t)AGX_RND_C0_ONLY);
    for (unsigned i = 0; i < AGX_RB_COUNT; i++)
        CHECK_EQ(secs0_user_leaf(rc, i), !(AGX_RND_C0_ONLY >> i & 1));
    pl_unboot(wr_dev, wr_uat);
}

/* SECDEF: the code default (RenderUserOff 0x87c = CH_TA CH_3D TA 3D PMS CSW, KsmUserOff = ABI SCR Z58 HEAP CS CTX PBD) maps exactly the remaining set in a fresh slot: PML / PMB / RTM and the kick-queue-free rest stay, UMA UMAL UMAB HWM stay */
TEST(secdef_the_default_maps_exactly_the_remaining_set) {
    static struct agx_gpu_rctx_pool pa;
    const struct agx_gpu_render_policy drv = agx_gpu_render_policy_driver();
    const uint32_t roff = (1u << AGX_RB_CH_TA) | (1u << AGX_RB_CH_3D) | (1u << AGX_RB_TA) | (1u << AGX_RB_3D) | (1u << AGX_RB_PMS) | (1u << AGX_RB_CSW);
    const uint32_t koff = (1u << AGX_KSM_B_ABI) | (1u << AGX_KSM_B_SCR) | (1u << AGX_KSM_B_Z58) | (1u << AGX_KSM_B_HEAP) | (1u << AGX_KSM_B_CS) | (1u << AGX_KSM_B_CTX) | (1u << AGX_KSM_B_PBD);
    struct agx_gpu_rctx *rc = NULL;
    struct agx_gpu_rctx_res res;
    uint64_t wr_dev, wr_uat;

    CHECK_EQ((uint32_t)AGX_RND_USER_OFF_DEFAULT, roff);
    CHECK_EQ((uint32_t)AGX_RND_USER_OFF_DEFAULT, 0x87cu);
    CHECK_EQ((uint32_t)AGX_KSM_USER_OFF_DEFAULT, koff);
    CHECK_EQ(AGX_RND_USER_OFF_DEFAULT & ~AGX_RND_USER_OFF_VALID, 0u); /* the default is inside the valid set */
    CHECK_EQ(AGX_KSM_USER_OFF_DEFAULT & ~AGX_KSM_USER_OFF_VALID, 0u);
    pl_boot(&wr_dev, &wr_uat);
    CHECK_EQ(boot_st, AGX_OK);
    script = SCRIPT_RENDER_Q;
    g.render_user_off = AGX_RND_USER_OFF_DEFAULT;
    g.ksm_user_off = AGX_KSM_USER_OFF_DEFAULT;
    agx_gpu_rctx_pool_init(&pa);
    (void)agx_gpu_rctx_pool_set_limit(&pa, 31);
    CHECK_EQ(agx_gpu_rctx_pool_acquire(&g, &pa, NULL, 20, &drv, &rc, &res), AGX_OK);
    CHECK_EQ(rc->rnd.c0_only, (uint32_t)(AGX_RND_C0_ONLY | roff));
    for (unsigned i = 0; i < AGX_RB_COUNT; i++)
        CHECK_EQ(secs0_user_leaf(rc, i), !((AGX_RND_C0_ONLY | roff) >> i & 1));
    CHECK(secs0_user_leaf(rc, AGX_RB_PML) && secs0_user_leaf(rc, AGX_RB_PMB) && secs0_user_leaf(rc, AGX_RB_RTM));
    for (unsigned b = 0; b < AGX_KSM_BUFS; b++) {
        const _Bool mapped = agx_uat_leaf_pa(&g.uctx[rc->ctx - 1].uat, g.ksm.b[b].gpu) == (g.ksm.b[b].pa & AGX_UAT_PA_MASK);

        if (koff >> b & 1)
            CHECK(!mapped); /* the removed KSM buffers: no user leaf */
        else if ((AGX_KSM_USER_OFF_VALID >> b & 1) && g.uctx[rc->ctx - 1].mirror >= 1)
            CHECK(mapped); /* UMA UMAL UMAB HWM stay */
    }
    pl_unboot(wr_dev, wr_uat);
}

/* SECDEF: a slot adopted under the 199 masks (policy 0) reconciles to the new default; then a registry 0 (reuse under policy 0) restores the 199 masks */
TEST(secdef_an_adopted_slot_under_the_old_masks_reconciles_to_the_default_and_registry_0_restores_199) {
    static struct agx_gpu_rctx_pool pa, pb;
    static struct agx_desc d;
    const struct agx_gpu_render_policy drv = agx_gpu_render_policy_driver();
    struct agx_gpu_rctx *rc = NULL;
    struct agx_gpu_rctx_res res;
    uint64_t wr_dev, wr_uat, xpa = 0;
    unsigned dropped = 9;

    pl_boot(&wr_dev, &wr_uat);
    CHECK_EQ(boot_st, AGX_OK);
    script = SCRIPT_RENDER_Q;
    g.render_user_off = 0;
    g.ksm_user_off = 0;
    agx_gpu_rctx_pool_init(&pa);
    (void)agx_gpu_rctx_pool_set_limit(&pa, 31);
    for (unsigned k = 0; k < 2; k++)
        CHECK_EQ(agx_gpu_rctx_pool_acquire(&g, &pa, NULL, 20, &drv, &rc, &res), AGX_OK);
    CHECK_EQ(agx_gpu_rctx_pool_park_all(&g, &pa), 0u);
    CHECK_EQ(agx_desc_rctx_reserve(&g, &pa, &xpa), AGX_OK);
    memset(&d, 0, sizeof d);
    d.pool_pa = 0;
    d.pool_high = d.pool_used = d.pool_bytes = UINT64_MAX >> 1;
    CHECK_EQ(agx_desc_capture_rctx(&d, &g, &pa, &xpa), 2u);
    for (unsigned k = 0; k < AGX_GPU_UCTX_N; k++)
        g.uctx[k] = (struct agx_ksm_uctx){0};
    g.render_user_off = AGX_RND_USER_OFF_DEFAULT;
    g.ksm_user_off = AGX_KSM_USER_OFF_DEFAULT;
    agx_gpu_rctx_pool_init(&pb);
    (void)agx_gpu_rctx_pool_set_limit(&pb, 31);
    log_reset();
    CHECK_EQ(agx_attach_adopt_rctx(&d, &g, &pb, &dropped), AGX_OK);
    CHECK_EQ(dropped, 0u);
    CHECK(strstr(logtext, "reconciled (adopt)") != NULL);
    for (unsigned s = 0; s < 2; s++) {
        const struct agx_gpu_rctx *r = &pb.rc[s];

        CHECK_EQ(r->rnd.c0_only, (uint32_t)(AGX_RND_C0_ONLY | AGX_RND_USER_OFF_DEFAULT));
        for (unsigned i = 0; i < AGX_RB_COUNT; i++)
            CHECK_EQ(secs0_user_leaf(r, i), !((AGX_RND_C0_ONLY | AGX_RND_USER_OFF_DEFAULT) >> i & 1));
        CHECK(agx_uat_leaf_pa(&g.uctx[r->ctx - 1].uat, g.ksm.b[AGX_KSM_B_HEAP].gpu) == 0);
        CHECK(agx_uat_leaf_pa(&g.uctx[r->ctx - 1].uat, g.ksm.b[AGX_KSM_B_PBD].gpu) == 0);
    }
    /* the admin writes 0 to both registry values: the next reuse is the 199 policy again */
    g.render_user_off = 0;
    g.ksm_user_off = 0;
    CHECK_EQ(agx_gpu_rctx_pool_acquire(&g, &pb, NULL, 20, &drv, &rc, &res), AGX_OK);
    CHECK_EQ(rc->rnd.c0_only, (uint32_t)AGX_RND_C0_ONLY);
    for (unsigned i = 0; i < AGX_RB_COUNT; i++)
        CHECK_EQ(secs0_user_leaf(rc, i), !(AGX_RND_C0_ONLY >> i & 1));
    CHECK(agx_uat_leaf_pa(&g.uctx[rc->ctx - 1].uat, g.ksm.b[AGX_KSM_B_HEAP].gpu) != 0);
    pl_unboot(wr_dev, wr_uat);
}

/* SECDEF: PML, PMB and RTM are never removed: not by any policy word, in a fresh slot or a reconcile, and the registry reader (by its text) refuses and logs them; the defaults sit in the reader */
TEST(secdef_pml_pmb_rtm_are_never_removed_and_the_reader_defaults_and_logs) {
    static struct agx_gpu_rctx_pool pa;
    const struct agx_gpu_render_policy drv = agx_gpu_render_policy_driver();
    const uint32_t keep = (1u << AGX_RB_PML) | (1u << AGX_RB_PMB) | (1u << AGX_RB_RTM);
    struct agx_gpu_rctx *rc = NULL;
    struct agx_gpu_rctx_res res;
    uint64_t wr_dev, wr_uat;
    static char src[4u << 20];
    FILE *fp = fopen(AGX_CORE_DIR "/../wddm/agx_wddm_aux.c", "rb");
    size_t n = fp ? fread(src, 1, sizeof src - 1, fp) : 0;

    if (fp)
        fclose(fp);
    src[n] = 0;
    CHECK(n > 0);
    CHECK_EQ(AGX_RND_USER_OFF_KEEP, keep);
    CHECK_EQ(AGX_RND_USER_OFF_VALID & keep, 0u);
    CHECK_EQ(agx_rnd_policy_c0_only(0xffffffffu) & keep, 0u);
    CHECK_EQ(agx_rnd_policy_c0_only(keep), (uint32_t)AGX_RND_C0_ONLY);
    CHECK(strstr(src, "p->render_user_off = AGX_RND_USER_OFF_DEFAULT;") != NULL && strstr(src, "p->ksm_user_off = AGX_KSM_USER_OFF_DEFAULT;") != NULL);
    CHECK(strstr(src, "p->render_user_off & AGX_RND_USER_OFF_KEEP)") != NULL && strstr(src, "refused, the GPU needs them there") != NULL);
    pl_boot(&wr_dev, &wr_uat);
    CHECK_EQ(boot_st, AGX_OK);
    script = SCRIPT_RENDER_Q;
    g.render_user_off = 0xffffffffu; /* everything the policy could ever name */
    g.ksm_user_off = 0;
    agx_gpu_rctx_pool_init(&pa);
    (void)agx_gpu_rctx_pool_set_limit(&pa, 31);
    CHECK_EQ(agx_gpu_rctx_pool_acquire(&g, &pa, NULL, 20, &drv, &rc, &res), AGX_OK);
    CHECK_EQ(rc->rnd.c0_only & keep, 0u);
    CHECK(secs0_user_leaf(rc, AGX_RB_PML) && secs0_user_leaf(rc, AGX_RB_PMB) && secs0_user_leaf(rc, AGX_RB_RTM));
    g.render_user_off = 0;
    pl_unboot(wr_dev, wr_uat);
}

/* SECS2 (F3): the per-process cap: three latches refuse the process, the count never wraps, a clean submission counts nothing */
TEST(secs2_a_process_is_refused_after_three_latches) {
    unsigned n = 0;

    CHECK(!agx_latch_proc_refused(n));
    agx_latch_proc_note(&n, 0);
    CHECK_EQ(n, 0u);
    for (unsigned i = 1; i <= AGX_LATCH_PROC_CAP; i++) {
        CHECK(!agx_latch_proc_refused(n));
        agx_latch_proc_note(&n, 1);
        CHECK_EQ(n, i);
    }
    CHECK(agx_latch_proc_refused(n));
    n = 0xffffffffu;
    agx_latch_proc_note(&n, 1);
    CHECK_EQ(n, 0xffffffffu);
    CHECK_EQ(AGX_LATCH_PROC_CAP, 3u);
}

/* SECS2: the Windows glue (compiled by the gate's build-all) reads, by its text: the worker clears latch_fault and latch_pm, TestInject 5 is the S2-only latch and counts against the process, the cap refuses before the submission and the count follows the result, DestroyProcess frees the process (the count dies with it) */
TEST(secs2_the_glue_wires_the_cap_the_worker_and_test_inject_5) {
    FILE *fp = fopen(AGX_CORE_DIR "/../wddm/agx_wddm.c", "rb");
    static char src[4u << 20];
    size_t n = fp ? fread(src, 1, sizeof src - 1, fp) : 0;

    if (fp)
        fclose(fp);
    src[n] = 0;
    CHECK(n > 0);
    CHECK(strstr(src, "if (agx_gpu_latch_worker_owned(&a->g)) { /* SECS2") != NULL);
    CHECK(strstr(src, "if (agx_gpu_latch_worker_owned(&a->g))\n                agx_wddm_fault_recover") != NULL);
    CHECK(strstr(src, "a->g.latch_fault = a->g.latch_pm = 0;") != NULL);
    CHECK(strstr(src, "case 5: /* SECS2") != NULL && strstr(src, "a->g.latch_pm = 1;") != NULL && strstr(src, "agx_latch_proc_note(&c->proc->latches, 1);") != NULL);
    CHECK(strstr(src, "if (ti == 3 || ti == 4) {") != NULL);
    CHECK(strstr(src, "agx_latch_proc_refused(c->proc->latches)") != NULL && strstr(src, "agx_latch_proc_note(&c->proc->latches, res.latched_now);") != NULL);
    CHECK(strstr(src, "agx_latch_proc_refused(c->proc->latches)") < strstr(src, "agx_gpu_submit_render_proc(&a->g, c->rc"));
}

/* SECS2 (S3 prep): the reconcile invalidates through the fail-closed helper: with no CPU tlbi hook, or a hook that reports failure, a reconcile that changed a mapping is NOT done: the adopted slot is dropped, never kept with live translations; with a working hook it is adopted as before */
static void secs2_failing_tlbi(agx_os *os, uint64_t operand)
{
    (void)operand;
    os->tlbi_failed = 1;
}

TEST(secs2_the_reconcile_invalidate_fails_closed_without_a_hook_or_when_the_hook_fails) {
    static struct agx_gpu_rctx_pool pa, pb;
    static struct agx_desc d;
    const struct agx_gpu_render_policy drv = agx_gpu_render_policy_driver();
    const uint32_t off = (1u << AGX_RB_TA) | (1u << AGX_RB_3D);
    struct agx_gpu_rctx *rc = NULL;
    struct agx_gpu_rctx_res res;
    uint64_t wr_dev, wr_uat, xpa = 0;
    void (*const good)(agx_os *, uint64_t) = f.os.tlbi_asid;

    pl_boot(&wr_dev, &wr_uat);
    CHECK_EQ(boot_st, AGX_OK);
    script = SCRIPT_RENDER_Q;
    agx_gpu_rctx_pool_init(&pa);
    (void)agx_gpu_rctx_pool_set_limit(&pa, 31);
    for (unsigned k = 0; k < 2; k++)
        CHECK_EQ(agx_gpu_rctx_pool_acquire(&g, &pa, NULL, 20, &drv, &rc, &res), AGX_OK);
    CHECK_EQ(agx_gpu_rctx_pool_park_all(&g, &pa), 0u);
    CHECK_EQ(agx_desc_rctx_reserve(&g, &pa, &xpa), AGX_OK);
    memset(&d, 0, sizeof d);
    d.pool_pa = 0;
    d.pool_high = d.pool_used = d.pool_bytes = UINT64_MAX >> 1;
    CHECK_EQ(agx_desc_capture_rctx(&d, &g, &pa, &xpa), 2u);
    for (unsigned variant = 0; variant < 3; variant++) {
        unsigned dropped = 9, tlbis = f.tlbis;

        for (unsigned k = 0; k < AGX_GPU_UCTX_N; k++)
            g.uctx[k] = (struct agx_ksm_uctx){0};
        g.render_user_off = off;
        f.os.tlbi_failed = 0;
        f.os.tlbi_asid = variant == 0 ? NULL : variant == 1 ? secs2_failing_tlbi : good;
        agx_gpu_rctx_pool_init(&pb);
        (void)agx_gpu_rctx_pool_set_limit(&pb, 31);
        log_reset();
        (void)agx_attach_adopt_rctx(&d, &g, &pb, &dropped);
        if (variant < 2) {
            CHECK_EQ(dropped, 2u); /* both slots: the unmap is not real, the slot is lost, not reused with live translations */
            CHECK(strstr(logtext, "NOT done") != NULL || strstr(logtext, "invalidate refused") != NULL || strstr(logtext, "FAILED") != NULL);
            CHECK(strstr(logtext, "reconciled (adopt)") == NULL);
        } else {
            CHECK_EQ(dropped, 0u);
            CHECK(f.tlbis >= tlbis + 2);
            CHECK(strstr(logtext, "reconciled (adopt)") != NULL);
        }
        f.os.tlbi_failed = 0;
    }
    f.os.tlbi_asid = good;
    g.render_user_off = 0;
    pl_unboot(wr_dev, wr_uat);
}

/* a fresh slot created under a policy is born with it: no user leaf for the removed buffers, no reconcile needed */
TEST(secs0_a_slot_created_under_a_policy_is_born_without_the_removed_user_leaves) {
    static struct agx_gpu_rctx_pool pa;
    const struct agx_gpu_render_policy drv = agx_gpu_render_policy_driver();
    const uint32_t off = (1u << AGX_RB_CSW) | (1u << AGX_RB_PMS) | (1u << AGX_RB_TA);
    struct agx_gpu_rctx *rc = NULL;
    struct agx_gpu_rctx_res res;
    uint64_t wr_dev, wr_uat;

    pl_boot(&wr_dev, &wr_uat);
    CHECK_EQ(boot_st, AGX_OK);
    script = SCRIPT_RENDER_Q;
    g.render_user_off = off;
    agx_gpu_rctx_pool_init(&pa);
    (void)agx_gpu_rctx_pool_set_limit(&pa, 31);
    log_reset();
    CHECK_EQ(agx_gpu_rctx_pool_acquire(&g, &pa, NULL, 20, &drv, &rc, &res), AGX_OK);
    CHECK_EQ(rc->rnd.c0_only, (uint32_t)(AGX_RND_C0_ONLY | off));
    for (unsigned i = 0; i < AGX_RB_COUNT; i++)
        CHECK_EQ(secs0_user_leaf(rc, i), !((AGX_RND_C0_ONLY | off) >> i & 1));
    CHECK(strstr(logtext, "masks (create)") != NULL);
    /* SECDEF: a policy that asks for PML / PMB / RTM is masked: they and their aliases keep their user leaves */
    CHECK(secs0_user_leaf(rc, AGX_RB_PML) && secs0_user_leaf(rc, AGX_RB_PMB) && secs0_user_leaf(rc, AGX_RB_RTM));
    pl_unboot(wr_dev, wr_uat);
}

/* SECPLAN section 5: every bank-1 leaf the driver writes has a permission index in {0, 4, 6} (FW, FWBUF_RO, FWBUF_RW / SHARED_RW), after the full bring-up and a render slot: no GPU_RW leaf lives in bank 1 */
TEST(secs0_every_bank1_leaf_has_a_permission_index_of_0_4_or_6) {
    static struct agx_gpu_rctx_pool pa;
    const struct agx_gpu_render_policy drv = agx_gpu_render_policy_driver();
    struct agx_gpu_rctx *rc = NULL;
    struct agx_gpu_rctx_res res;
    uint64_t wr_dev, wr_uat;
    unsigned n = 0, seen[8] = {0};
    const struct agx_uat *tabs[2];

    pl_boot(&wr_dev, &wr_uat);
    CHECK_EQ(boot_st, AGX_OK);
    script = SCRIPT_RENDER_Q;
    agx_gpu_rctx_pool_init(&pa);
    (void)agx_gpu_rctx_pool_set_limit(&pa, 31);
    CHECK_EQ(agx_gpu_rctx_pool_acquire(&g, &pa, NULL, 20, &drv, &rc, &res), AGX_OK);
    tabs[0] = g.dev.uat;
    tabs[1] = &g.uctx[rc->ctx - 1].uat;
    for (unsigned u = 0; u < 2; u++)
        for (unsigned t = 0; t < AGX_UAT_ROOT_ENTRIES; t++) {
            uint64_t **lt = tabs[u]->leaf[1][t];

            if (lt == NULL)
                continue;
            for (unsigned k = 0; k < AGX_UAT_TABLE_ENTRIES; k++) {
                if (lt[k] == NULL)
                    continue;
                for (unsigned e = 0; e < AGX_UAT_TABLE_ENTRIES; e++) {
                    const uint64_t pte = lt[k][e];
                    unsigned idx;

                    if (!(pte & 1))
                        continue;
                    idx = (unsigned)((pte >> 6 & 3) << 2 | (pte >> 54 & 1) << 1 | (pte >> 53 & 1));
                    CHECK(idx == 0 || idx == 4 || idx == 6);
                    seen[idx & 7]++;
                    n++;
                }
            }
        }
    (void)seen; /* n may be 0: this driver maps its firmware buffers through the shared slot-2 tables and bank 0; the test then pins "no bank-1 leaf at all", and any future bank-1 leaf must carry index 0, 4 or 6 */
    CHECK(n == 0 || seen[0] + seen[4] + seen[6] == n);
    pl_unboot(wr_dev, wr_uat);
}

/* SECNEXT (SECNEXT-DESIGN 4.1 (a)): the read-only bank-1 dump after the full bring-up and a render slot. Every named buffer resolves to a leaf whose permission index matches its class (the class options of agx_uat.c:
 * FWBUF_RO 0x009 -> 4, FWBUF_RW 0x00b -> 6, SHARED_RW 0x003 -> 6, FW 0x108 -> 0), the histogram covers every leaf and prints no `other`, and the dump writes nothing. This is the walk that makes
 * secs0_every_bank1_leaf_has_a_permission_index_of_0_4_or_6 non-vacuous: it reads the slot-2 L3 pages too. */
static unsigned bank1_field(const char *line, const char *key)
{
    const char *p = strstr(line, key);

    return p ? (unsigned)strtoul(p + strlen(key), NULL, 10) : 0xffffffffu;
}

TEST(secnext_bank1_dump_lists_every_buffer_with_its_index_and_the_histogram_has_no_other) {
    static struct agx_gpu_rctx_pool pa;
    const struct agx_gpu_render_policy drv = agx_gpu_render_policy_driver();
    struct agx_gpu_rctx *rc = NULL;
    struct agx_gpu_rctx_res res;
    struct agx_bank1_hist h;
    uint64_t wr_dev, wr_uat;
    const char *names[] = {"CFG", "RECORD", "BLOCK", "T2", "T1", "E4"};
    unsigned n_named = 0, n_resolved = 0;
    const char *hl;

    pl_boot(&wr_dev, &wr_uat);
    CHECK_EQ(boot_st, AGX_OK);
    script = SCRIPT_RENDER_Q;
    agx_gpu_rctx_pool_init(&pa);
    (void)agx_gpu_rctx_pool_set_limit(&pa, 31);
    CHECK_EQ(agx_gpu_rctx_pool_acquire(&g, &pa, NULL, 20, &drv, &rc, &res), AGX_OK);
    logtext[0] = 0;
    loglen = 0;
    agx_gpu_bank1_dump(&g, &pa);
    CHECK(strstr(logtext, "bank1: begin") != NULL && strstr(logtext, "bank1: end") != NULL);
    for (unsigned i = 0; i < sizeof names / sizeof names[0]; i++) {
        char key[32];
        const char *l;

        snprintf(key, sizeof key, "bank1: %s fwva", names[i]);
        l = strstr(logtext, key);
        CHECK(l != NULL);
        if (l == NULL)
            continue;
        n_named++;
        if (strstr(l, "unmapped") != NULL && strstr(l, "unmapped") < strchr(l, '\n'))
            continue; /* the fake bring-up may leave a buffer unmapped: counted below */
        n_resolved++;
        {
            const unsigned idx = bank1_field(l, " idx ");

            if (i < 3)
                CHECK_EQ(idx, 4); /* CFG, RECORD, BLOCK: FWBUF_RO */
            else
                CHECK_EQ(idx, 6); /* T2 FWBUF_RW, T1 / E4 SHARED_RW */
        }
    }
    CHECK_EQ(n_named, 6);
    CHECK(n_resolved >= 1); /* the fake bring-up maps at least some of them through slot 2 */
    hl = strstr(logtext, "bank1: leaves ");
    CHECK(hl != NULL);
    if (hl != NULL) {
        CHECK_EQ(bank1_field(hl, "other "), 0);
        CHECK(bank1_field(hl, "bank1: leaves ") > 0);
        CHECK_EQ(bank1_field(hl, "bank1: leaves "), bank1_field(hl, "idx0 ") + bank1_field(hl, "idx4 ") + bank1_field(hl, "idx6 "));
    }
    agx_bank1_hist_walk(g.dev.uat, &h);
    CHECK_EQ(h.other, 0);
    CHECK_EQ(h.leaves, h.idx0 + h.idx4 + h.idx6);
    CHECK(h.leaves > 0); /* no longer vacuous: the slot-2 leaves are walked */
    /* a leaf with another index is reported as `other` with its VA and PTE (index 5 = PTE[7:6] 01, bit 53) */
    {
        struct agx_bank1_hist t = {0};

        agx_bank1_hist_add(&t, 0x10000, 0x403 | 1ull << 6 | 1ull << 53);
        CHECK_EQ(t.other, 1);
        CHECK_EQ(t.other_va, 0x10000);
        agx_bank1_hist_add(&t, 0x14000, 0x403); /* idx 0 */
        agx_bank1_hist_add(&t, 0x18000, 0); /* not valid: not counted */
        CHECK_EQ(t.leaves, 2);
        CHECK_EQ(t.idx0, 1);
    }
    pl_unboot(wr_dev, wr_uat);
}

TEST(faultrec_the_glue_kills_the_process_and_no_hang_is_reported) {
    FILE *fp = fopen(AGX_CORE_DIR "/../wddm/agx_wddm.c", "rb");
    static char src[4u << 20];
    size_t n = fp ? fread(src, 1, sizeof src - 1, fp) : 0;
    const char *kill, *note;

    if (fp)
        fclose(fp);
    src[n] = 0;
    CHECK(n > 0);
    kill = strstr(src, "if (res.user_fault && c->proc != NULL) { /* FAULTREC");
    note = strstr(src, "agx_latch_proc_note(&c->proc->latches, res.latched_now);");
    CHECK(kill != NULL && note != NULL && note < kill);
    CHECK(strstr(kill, "c->proc->latches = AGX_LATCH_PROC_CAP;") != NULL && strstr(kill, "InterlockedIncrement(&a->user_fault_kills);") != NULL);
    CHECK(strstr(src, "a->last_user_fault = res.user_fault ? TRUE : FALSE;") != NULL);
    CHECK(strstr(src, "*hung = st == AGX_ETIMEDOUT && res.why == AGX_SUBMIT_WHY_HUNG;") != NULL); /* the fault result is AGX_EIO / FAULT: never a hang */
    CHECK(strstr(src, "\" user_fault_kills \"") != NULL);
}


static void fr3_begin(unsigned at, _Bool stop, uint32_t ctx)
{
    compute_ctx();
    g.dm_done = 1; /* an earlier test of this file may have left the device without the DM step: this one needs the compute path ready */
    crc.ctx = ctx;
    g.uctx[ctx - 1].ready = 1;
    script = SCRIPT_RECOVER;
    recoveries = 0;
    recover_cycles = 1;
    fw_stops = 0;
    for (unsigned i = 0; i < 64; i++)
        fr2_bank_st[i] = fr2_bank_aw[i] = 0;
    fr2_bank_st[2] = FR2_P200_ST; /* d800 = 2: select_src 8 */
    fr2_bank_aw[2] = FR2_P200_AW;
    fr3_prev_read = f.on_read;
    fr3_prev_clock = f.clock_on;
    f.on_read = fr2_bank_read;
    f.clock_on = 1;
    fr3_n = 0;
    fr3_at = at;
    fr3_stop = stop;
    fr3_any = 0;
    fr3_fired = 0;
    fr3_prev = fw_udelay;
    fw_udelay = fr3_udelay;
    g.fr3_off = 0;
    g.user_fault_off = 0;
    g.fwr.restart_latched = 0;
    g.cwait_fault_ends = 0;
    compute_blob();
}

TEST(faultrec3_compute_wait_ends_at_the_type4_and_self_stop_attributes_it_and_latches_for_the_worker) {
    struct agx_gpu_submit_res r;
    struct agx_gpu_hang_res h;
    agx_submit_limits l = limits();

    fr3_begin(5, 1, 2);
    CHECK_EQ(agx_gpu_submit_compute_proc(&g, &crc, &pvm, cache_cb, NULL, blob, blob_len, &l, 300, &r), AGX_EIO);
    CHECK(fr3_fired);
    CHECK_EQ(r.why, AGX_SUBMIT_WHY_FAULT);
    CHECK(r.steps_compute < 50u); /* ended at the stop, not after the 300 ms budget (3 s on the machine, past dxgkrnl's 2 s) */
    CHECK(r.user_fault && r.job.fault_ctx == 2u && r.job.fault_va == 0x7224080040ull);
    CHECK(g.partial_latched && g.latch_fault && !g.latch_hung && !g.latch_pm);
    CHECK(agx_gpu_latch_worker_owned(&g)); /* the worker's level-2 recovery re-registers the pool, dxgkrnl is never asked */
    CHECK_EQ(g.cwait_fault_ends, 1u);
    CHECK(g.cw.t4_us != AGX_CWAIT_NEVER && g.cw.st1_us != AGX_CWAIT_NEVER && g.cw.end == AGX_CWAIT_FAULT_STOP);
    CHECK(g.cwait_last_end_us < 300000u);
    CHECK(strstr(logtext, "agx: CWAIT: ctx 2 job ") != NULL && strstr(logtext, "end=fault-stop") != NULL);
    CHECK(strstr(logtext, "rcv kind 3 select_src 0x8") != NULL && strstr(logtext, "REC_ST at end 1") != NULL);
    CHECK(strstr(logtext, "agx: CWAIT: LOST ctx 2 attributed 1 (snap fresh 1 ctx 2 va 0x7224080040 st 0x80a6840211) user_fault_off 0 -> latch_fault") != NULL);
    CHECK(strstr(logtext, "MMU fault at the firmware stop") != NULL); /* the recovery's own snapshot of the same record */
    CHECK_EQ(g.ctx_sel, 0u);
    /* the worker's recovery clears the latch */
    fw_stops = 1;
    recoveries = 0;
    recover_cycles = 1;
    agx_gpu_hang_recover(&g, NULL, &h);
    CHECK(h.recovered && h.latch_cleared && !g.partial_latched);
    fr3_end();
}

TEST(faultrec3_a_type4_without_the_self_stop_keeps_the_full_wait) {
    struct agx_gpu_submit_res r;
    agx_submit_limits l = limits();

    fr3_begin(5, 0, 2);
    CHECK(agx_gpu_submit_compute_proc(&g, &crc, &pvm, cache_cb, NULL, blob, blob_len, &l, 60, &r) != AGX_OK);
    CHECK(fr3_fired);
    CHECK(r.steps_compute >= 60u); /* the whole budget: REC_ST stayed 0 */
    CHECK_EQ(g.cwait_fault_ends, 0u);
    CHECK(strstr(logtext, "end=budget") != NULL && strstr(logtext, "first REC_ST=1 at -1 us") != NULL);
    CHECK(!r.user_fault);
    fr3_end();
}

TEST(faultrec3_the_record_of_another_context_or_a_dwm_request_is_latched_but_not_attributed) {
    struct agx_gpu_submit_res r;
    agx_submit_limits l = limits();

    fr3_begin(5, 1, 1); /* the submitter is context 1, the record names context 2 */
    log_reset();
    CHECK_EQ(agx_gpu_submit_compute_proc(&g, &crc, &pvm, cache_cb, NULL, blob, blob_len, &l, 300, &r), AGX_EIO);
    CHECK(r.steps_compute < 50u);
    CHECK(!r.user_fault && g.partial_latched && g.latch_fault && !g.latch_hung);
    CHECK(strstr(logtext, "agx: CWAIT: LOST ctx 1 attributed 0 (snap fresh 1 ctx 2") != NULL);
    fr3_end();
    fr3_begin(5, 1, 2);
    g.user_fault_off = 1; /* dwm.exe, or no process known */
    CHECK_EQ(agx_gpu_submit_compute_proc(&g, &crc, &pvm, cache_cb, NULL, blob, blob_len, &l, 300, &r), AGX_EIO);
    CHECK(!r.user_fault && g.partial_latched && g.latch_fault);
    CHECK(strstr(logtext, "attributed 0 (snap fresh 1 ctx 2 va 0x7224080040 st 0x80a6840211) user_fault_off 1") != NULL);
    fr3_end();
}

TEST(faultrec3_with_the_registry_switch_the_wait_and_the_verdict_are_the_old_ones) {
    struct agx_gpu_submit_res r;
    agx_submit_limits l = limits();

    fr3_begin(5, 1, 2);
    g.fr3_off = 1;
    CHECK_EQ(agx_gpu_submit_compute_proc(&g, &crc, &pvm, cache_cb, NULL, blob, blob_len, &l, 60, &r), AGX_EIO);
    CHECK(r.steps_compute >= 60u);                 /* the full wait */
    CHECK(!r.user_fault && !g.partial_latched);    /* LOST, no attribution, no latch: package 201 */
    CHECK(strstr(logtext, "CWAIT: LOST") == NULL);
    CHECK_EQ(g.cwait_fault_ends, 0u);
    CHECK(strstr(logtext, "the job faulted in context 2 and was lost") != NULL);
    fr3_end();
}

TEST(faultrec3_context_0_compute_is_untouched_by_the_fault_stop) {
    struct agx_gpu_light_job r;

    ensure_boot();
    fr3_begin(3, 1, 1);
    fr3_any = 1; /* the event comes while the kernel-table job waits */
    g.ctx_sel = 0;
    CHECK(agx_gpu_light_compute(&g, 3, 20, &r) != AGX_OK);
    CHECK_EQ(g.cwait_fault_ends, 0u);
    CHECK(!g.cw.armed);
    fr3_end();
}

TEST(faultrec3_the_log_lines_the_counters_the_registry_value_and_the_gate_order_are_wired) {
    FILE *fp = fopen(AGX_CORE_DIR "/../wddm/agx_wddm.c", "rb");
    static char src[4u << 20];
    size_t n = fp ? fread(src, 1, sizeof src - 1, fp) : 0;
    const char *ent, *spin;

    if (fp)
        fclose(fp);
    src[n] = 0;
    CHECK(n > 0);
    ent = strstr(src, "agxkmd: %s: entered (gate %s, forced %d, last completed %u)");
    spin = ent != NULL ? strstr(ent, "for (tries = 0; !agx_wddm_gate_enter(a); tries++)") : NULL;
    CHECK(ent != NULL && spin != NULL && (size_t)(spin - ent) < 1500u); /* L3: the line sits in agx_wddm_engine_recover right before the gate spin */
    CHECK(strstr(src, "path=%s\\n\", (int)st, (int)res.why, res.passes_done, res.passes, a->sq_snap.n, path)") != NULL); /* L5 */
    CHECK(strstr(src, "path = \"compute\";") != NULL);
    CHECK(strstr(src, "\" cwait_fault_ends \"") != NULL && strstr(src, "\" fscan_scans \"") != NULL && strstr(src, "\" fscan_hits \"") != NULL &&
          strstr(src, "\" cwait_last_t4_us \"") != NULL && strstr(src, "\" cwait_last_end_us \"") != NULL); /* L6 */
    CHECK(strstr(src, "a->g.fr3_off = a->prm.fault_rec3_off != 0;") != NULL);
    fp = fopen(AGX_CORE_DIR "/../wddm/agx_wddm_aux.c", "rb");
    n = fp ? fread(src, 1, sizeof src - 1, fp) : 0;
    if (fp)
        fclose(fp);
    src[n] = 0;
    CHECK(strstr(src, "L\"FaultRec3Off\"") != NULL);
}

/* ---- KMDLATCH (RE-ANSWER-DILIGENTLATCH.md 2b): K1 (compute DONE + counted fault + REC_ST 1: inline recovery, attribution from the fresh snapshot, latch) and K2 (every entry latches a parked firmware
 * for the worker, nobody is killed), K3 (the diagnostic line). The fake firmware: the type-4 count and the stamp come in udelay k1_at, REC_ST 1 (the kind-3 packet) in udelay k1_st_at. ---- */
static unsigned k1_n, k1_at, k1_st_at;
static _Bool k1_force;
static void (*k1_prev)(fake_os *);

static void k1_udelay(fake_os *fo)
{
    if (k1_prev)
        k1_prev(fo);
    if (!(k1_force || k1_n != 0 || g.ctx_sel != 0)) /* counting starts with the job's own wait (the user context is selected) and goes on through the poll after it */
        return;
    f.clock_ticks += 24000u;
    k1_n++;
    if (k1_n == k1_at) {
        g.fwr.faults++;
        g.fwr.t4_ticks = f.clock_ticks;
        *rec_w(&g, AGX_KSM_B_STAMP, 4 * AGX_KSM_Q0) = g.nop_v; /* the stamp wins: the job is DONE */
    }
    if (k1_st_at != 0 && k1_n == k1_st_at) {
        uint8_t *blk = (uint8_t *)agx_gpu_rec_blk(&g);

        ((volatile uint32_t *)(blk + AGX_GPU_REC_CNT))[0] = (uint32_t)agx_gpu_rec_cnt(&g) + 1;
        *(volatile uint32_t *)(blk + AGX_E730_RCV_KIND) = 3;
        *(volatile uint64_t *)(blk + AGX_E730_RCV_SELECT) = 8;
        *(volatile uint32_t *)(blk + AGX_GPU_REC_ST) = 1;
    }
}

static void k1_begin(unsigned at, unsigned st_at, uint32_t ctx)
{
    fr3_begin(0, 0, ctx); /* the bank model, the recovery script (the firmware answers the ack), the latch state reset; its own udelay hook stays off (fr3_at 0) */
    k1_prev = fw_udelay;
    fw_udelay = k1_udelay;
    k1_n = 0;
    k1_force = 0;
    k1_at = at;
    k1_st_at = st_at;
    g.selfstop_off = 0;
    g.selfstop_k1 = g.selfstop_k2 = 0;
}

static void k1_end(void)
{
    fw_udelay = k1_prev;
    g.selfstop_off = 0;
    fr3_end();
}

TEST(kmdlatch_k1_done_with_a_counted_fault_and_the_firmware_parked_recovers_inline_attributes_and_latches) {
    struct agx_gpu_submit_res r;
    struct agx_gpu_hang_res h;
    agx_submit_limits l = limits();

    k1_begin(1, 1, 2); /* the type-4, the stamp and REC_ST 1 in the same step */
    CHECK_EQ(agx_gpu_submit_compute_proc(&g, &crc, &pvm, cache_cb, NULL, blob, blob_len, &l, 300, &r), AGX_EIO);
    CHECK_EQ(r.why, AGX_SUBMIT_WHY_FAULT);
    CHECK_EQ(recoveries, 1u);                                                              /* the inline recovery ran, once */
    CHECK_EQ(agx_gpu_rec_u32(&g, AGX_GPU_REC_ST), 0u);                                     /* the firmware is released: state 0 */
    CHECK(r.user_fault && r.job.fault_ctx == 2u && r.job.fault_va == 0x7224080040ull);     /* attributed from the FRESH snapshot the inline recovery took */
    CHECK(g.partial_latched && g.latch_fault && !g.latch_hung && !g.latch_pm);
    CHECK(agx_gpu_latch_worker_owned(&g));
    CHECK_EQ(g.selfstop_k1, 1u);
    CHECK(crc.rnd.hw[0] == 0 && crc.rnd.hw[1] == 0 && crc.rnd.queues == 0);
    CHECK(strstr(logtext, "KMDLATCH K1: compute DONE with a counted fault") != NULL);
    CHECK(strstr(logtext, "agx: CWAIT: SELFSTOP ctx 2 attributed 1 (snap fresh 1 ctx 2 va 0x7224080040 st 0x80a6840211) user_fault_off 0 -> latch_fault") != NULL);
    /* the worker's recovery (REC_ST 0: the normal stop word, ack, reset) clears the latch */
    fw_stops = 1;
    recoveries = 0;
    recover_cycles = 1;
    agx_gpu_hang_recover(&g, NULL, &h);
    CHECK(h.recovered && h.latch_cleared && !g.partial_latched);
    k1_end();
}

TEST(kmdlatch_k1_a_late_type4_is_caught_by_the_bounded_poll_and_a_foreign_context_is_not_killed) {
    struct agx_gpu_submit_res r;
    agx_submit_limits l = limits();

    k1_begin(1, 2, 1); /* REC_ST 1 shows one poll step after the stamp; the submitter is context 1, the record names context 2 */
    CHECK_EQ(agx_gpu_submit_compute_proc(&g, &crc, &pvm, cache_cb, NULL, blob, blob_len, &l, 300, &r), AGX_EIO);
    CHECK_EQ(recoveries, 1u);
    CHECK(!r.user_fault);                       /* the innocent submitter is not killed */
    CHECK(g.partial_latched && g.latch_fault);  /* the episode is still recovered and latched for the worker */
    CHECK(strstr(logtext, "agx: CWAIT: SELFSTOP ctx 1 attributed 0 (snap fresh 1 ctx 2") != NULL);
    k1_end();
}

TEST(kmdlatch_k1_with_rec_st_0_or_the_knob_off_the_done_fault_verdict_is_unchanged) {
    struct agx_gpu_submit_res r;
    agx_submit_limits l = limits();

    k1_begin(1, 0, 2); /* a counted fault, REC_ST never 1 */
    CHECK_EQ(agx_gpu_submit_compute_proc(&g, &crc, &pvm, cache_cb, NULL, blob, blob_len, &l, 300, &r), AGX_EIO);
    CHECK_EQ(r.why, AGX_SUBMIT_WHY_FAULT);
    CHECK_EQ(recoveries, 0u);
    CHECK(!r.user_fault && !g.partial_latched && g.selfstop_k1 == 0);
    CHECK(strstr(logtext, "the job completed but a UAT fault was counted meanwhile") != NULL && strstr(logtext, "KMDLATCH") == NULL);
    k1_end();
    k1_begin(1, 1, 2); /* REC_ST 1, but the registry knob SelfStopRec 0 */
    g.selfstop_off = 1;
    CHECK_EQ(agx_gpu_submit_compute_proc(&g, &crc, &pvm, cache_cb, NULL, blob, blob_len, &l, 300, &r), AGX_EIO);
    CHECK_EQ(recoveries, 0u);
    CHECK(!r.user_fault && !g.partial_latched && g.selfstop_k1 == 0);
    CHECK_EQ(agx_gpu_rec_u32(&g, AGX_GPU_REC_ST), 1u); /* today's behaviour: nobody acks it */
    CHECK(strstr(logtext, "KMDLATCH") == NULL);
    k1_end();
    k1_begin(1, 1, 2); /* KMDLATCH-REVIEW: REC_ST 1, but the firmware crashed earlier: nothing is sent to it (agx_gpu_hang_recover's rule) */
    g.fw_crashed = 1;
    CHECK_EQ(agx_gpu_submit_compute_proc(&g, &crc, &pvm, cache_cb, NULL, blob, blob_len, &l, 300, &r), AGX_EIO);
    g.fw_crashed = 0;
    CHECK_EQ(recoveries, 0u);
    CHECK(!r.user_fault && g.selfstop_k1 == 0);
    k1_end();
}

/* a device with an allocated render instance (an earlier test of this file may have left it without one) */
static void k2_alloc(void)
{
    struct agx_gpu_light_render lr;
    size_t n = rpl_synth();

    booted = 0; /* a boot of its own: the earlier tests of this file leave the device without a render instance */
    ensure_boot();
    script = SCRIPT_DM;
    CHECK_EQ(agx_gpu_light_queue_setup(&g, 20), AGX_OK);
    script = SCRIPT_RENDER_Q;
    (void)agx_gpu_light_render(&g, rpl_img, n, NULL, 0, 1, 3, &lr); /* the queue setup (the stamps do not arrive) ... */
    script = SCRIPT_RENDER;
    recover_cycles = 1;
    recoveries = 0;
    g.selfstop_off = 0;
    CHECK_EQ(agx_gpu_light_render(&g, rpl_img, n, NULL, 0, 2, 20, &lr), AGX_OK); /* ... then one job that completes */
    script = SCRIPT_NONE;
    CHECK(g.rnd.allocated);
}

TEST(kmdlatch_k2_every_entry_latches_a_parked_firmware_for_the_worker_and_refuses_without_killing) {
    struct agx_gpu_submit_res r;
    agx_submit_limits l = limits();
    enum agx_gpu_job_outcome oc = AGX_GPU_JOB_DONE;

    /* the compute entry */
    k1_begin(0, 0, 2);
    *(volatile uint32_t *)(agx_gpu_rec_blk(&g) + AGX_GPU_REC_ST) = 1;
    CHECK_EQ(agx_gpu_submit_compute_proc(&g, &crc, &pvm, cache_cb, NULL, blob, blob_len, &l, 60, &r), AGX_EPOLICY);
    CHECK_EQ(r.why, AGX_SUBMIT_WHY_LATCHED);
    CHECK(!r.user_fault && !r.latched_now);
    CHECK(g.partial_latched && g.latch_fault && !g.latch_hung && !g.latch_pm && agx_gpu_latch_worker_owned(&g));
    CHECK_EQ(g.selfstop_k2, 1u);
    CHECK(strstr(logtext, "KMDLATCH: compute submit: the firmware is parked at REC_ST 1 without a host ack") != NULL);
    CHECK(!agx_gpu_selfstop_latch(&g, "again")); /* already latched: no second count, no overwrite of the kind */
    CHECK_EQ(g.selfstop_k2, 1u);
    k1_end();
    /* the light path */
    k1_begin(0, 0, 2);
    *(volatile uint32_t *)(agx_gpu_rec_blk(&g) + AGX_GPU_REC_ST) = 1;
    CHECK_EQ(agx_gpu_light_render_prepare(&g, 20, "test", &oc), AGX_EPOLICY);
    CHECK_EQ(oc, AGX_GPU_JOB_NOT_SENT);
    CHECK(g.partial_latched && g.latch_fault);
    k1_end();
    /* the render entry (submit_on_current, the device's own instance and a submitter's) */
    k2_alloc();
    submit_ctx(0);
    blob_build(1);
    g.selfstop_off = 0;
    *(volatile uint32_t *)(agx_gpu_rec_blk(&g) + AGX_GPU_REC_ST) = 1;
    CHECK_EQ(agx_gpu_submit_render(&g, blob, blob_len, &l, 20, &r), AGX_EPOLICY);
    CHECK_EQ(r.why, AGX_SUBMIT_WHY_LATCHED);
    CHECK(!r.user_fault && g.partial_latched && g.latch_fault);
    fr3_end();
    /* a healthy firmware (REC_ST 0), or the knob off: nothing is latched */
    k2_alloc();
    submit_ctx(0);
    CHECK(!agx_gpu_selfstop_latch(&g, "healthy") && !g.partial_latched);
    *(volatile uint32_t *)(agx_gpu_rec_blk(&g) + AGX_GPU_REC_ST) = 1;
    g.selfstop_off = 1;
    CHECK(!agx_gpu_selfstop_latch(&g, "knob off") && !g.partial_latched);
    g.selfstop_off = 0;
    fr3_end();
}

TEST(kmdlatch_k2_a_render_job_whose_stamps_won_against_the_type4_is_a_fault_latch_not_a_kill) {
    struct agx_gpu_submit_res r;
    agx_submit_limits l = limits();

    k2_alloc();
    submit_ctx(0);
    blob_build(1);
    g.selfstop_off = 0;
    g.selfstop_k2 = 0;
    CHECK_EQ(agx_rnd_cfg_set(&g.rnd.rpl.cfg_pre, AGX_RK_CTX, 2), AGX_OK);
    k1_prev = fw_udelay;
    fw_udelay = k1_udelay;
    k1_n = 0;
    k1_at = 0;
    k1_st_at = 1; /* REC_ST 1 with no type-4 counted, while the job stamps */
    k1_force = 1;
    CHECK_EQ(agx_gpu_submit_render(&g, blob, blob_len, &l, 100, &r), AGX_EIO);
    k1_force = 0;
    fw_udelay = k1_prev;
    CHECK(r.job.done && r.job.selfstop && r.job.new_faults == 0);
    CHECK_EQ(r.why, AGX_SUBMIT_WHY_FAULT);
    CHECK(!r.user_fault && g.partial_latched && g.latch_fault);
    CHECK_EQ(g.selfstop_k2, 1u);
    fr3_end();
}

TEST(kmdlatch_the_registry_knob_the_poll_dpc_and_the_worker_are_wired) {
    FILE *fp = fopen(AGX_CORE_DIR "/../wddm/agx_wddm.c", "rb");
    static char src[4u << 20];
    size_t n = fp ? fread(src, 1, sizeof src - 1, fp) : 0;
    const char *dpc;

    if (fp)
        fclose(fp);
    src[n] = 0;
    CHECK(n > 0);
    CHECK(strstr(src, "a->g.selfstop_off = a->prm.selfstop_rec == 0;") != NULL);
    dpc = strstr(src, "if (a->submit_busy) /* a submission is running at PASSIVE_LEVEL");
    CHECK(dpc != NULL && strstr(dpc, "agx_gpu_selfstop_latch(&a->g, \"poll DPC\")") != NULL && (size_t)(strstr(dpc, "agx_gpu_selfstop_latch(&a->g, \"poll DPC\")") - dpc) < 400u); /* after the gate check: never during a submission or a recovery */
    CHECK(strstr(src, "KMDLATCH K2: the poll DPC latched a parked firmware while the queue was empty") != NULL);
    CHECK(strstr(src, "agx_gpu_selfstop_latch(&a->g, \"poll DPC\") && InterlockedCompareExchange(&a->sq_state, 2, 2) == 2)") != NULL); /* KMDLATCH-REVIEW: no KeSetEvent before agx_wddm_sq_start initialised sq_event */
    fp = fopen(AGX_CORE_DIR "/../wddm/agx_wddm_aux.c", "rb");
    n = fp ? fread(src, 1, sizeof src - 1, fp) : 0;
    if (fp)
        fclose(fp);
    src[n] = 0;
    CHECK(strstr(src, "{L\"SelfStopRec\", offsetof(struct agx_params, selfstop_rec)}") != NULL);
    CHECK(strstr(src, "p->selfstop_rec = 1;") != NULL); /* default ON */
}

/* R8 (byte-equal at the default): with ChainPasses unset the serial path writes exactly what it wrote before CHAIN stage 1. This test runs a 3-pass process submission, with and without the CHAINOK flag, and (when AGX_CHAIN_DUMP names
 * a file) prints an FNV-1a hash of every buffer a job writes, the kick rings, the PB descriptor table and the instance's counters; tools/agxpkg/chain/r8-dump.sh runs it on trunk and on this branch and diffs the two files. */
static uint64_t fnv(const void *p, size_t n)
{
    const uint8_t *b = p;
    uint64_t h = 0xcbf29ce484222325ull;

    for (size_t i = 0; i < n; i++)
        h = (h ^ b[i]) * 0x100000001b3ull;
    return h;
}

TEST(r8_the_serial_path_with_chainpasses_unset_writes_the_same_bytes_as_trunk) {
    static const struct { const char *nm; unsigned b; } bufs[] = {{"KQ_TA", AGX_RB_KQ_TA}, {"KQ_3D", AGX_RB_KQ_3D}, {"CH_TA", AGX_RB_CH_TA}, {"CH_3D", AGX_RB_CH_3D}, {"TA", AGX_RB_TA}, {"3D", AGX_RB_3D},
                                                                  {"PMS", AGX_RB_PMS}, {"PML", AGX_RB_PML}, {"RTM", AGX_RB_RTM}, {"STREAM", AGX_RB_STREAM}, {"CSW", AGX_RB_CSW}, {"ARR", AGX_RB_ARR}};
    struct agx_gpu_submit_res r;
    agx_submit_limits l = limits();
    const char *path = getenv("AGX_CHAIN_DUMP");
    FILE *fp = path ? fopen(path, "w") : NULL;

    for (unsigned flagged = 0; flagged < 2; flagged++) {
        proc_ctx();
        proc_vm(1);
        blob_build(3);
        if (flagged)
            patch32(24, (uint32_t)(0x80)); /* the CHAINOK bit by value: trunk has no name for it, and its validator refuses it: the blob is checked only on this branch */
        if (flagged && agx_submit_validate(blob, blob_len, &l) != AGX_SUBMIT_OK)
            continue; /* trunk: E_FLAGS, nothing to compare */
        CHECK_EQ(agx_gpu_submit_render_proc(&g, NULL, &pvm, cache_cb, NULL, blob, blob_len, &l, 20, &r), AGX_OK);
        if (fp == NULL)
            continue;
        fprintf(fp, "run %u: passes_done %u job_n %u ts %llu %llu val %x %x count %u %u prev3d %d last %llu %llu\n", flagged, r.passes_done, (unsigned)g.rnd.job_n, (unsigned long long)g.rnd.ts[0], (unsigned long long)g.rnd.ts[1],
                (unsigned)g.rnd.val_ta, (unsigned)g.rnd.val_3d, (unsigned)g.rnd.count[0], (unsigned)g.rnd.count[1], (int)g.rnd.have_prev3d, (unsigned long long)g.rnd.last_ta_ts, (unsigned long long)g.rnd.last_3d_ts);
        for (unsigned i = 0; i < sizeof bufs / sizeof bufs[0]; i++) {
            const struct agx_ksm_buf *b = &g.rnd.b[bufs[i].b];

            fprintf(fp, "run %u: %s va-dependent-hash %016llx gpu %llx fw %llx bytes %zu\n", flagged, bufs[i].nm, (unsigned long long)fnv(b->va, b->bytes < 0x40000 ? b->bytes : 0x40000), (unsigned long long)b->gpu, (unsigned long long)b->fwva, b->bytes);
        }
        fprintf(fp, "run %u: PBD %016llx\n", flagged, (unsigned long long)fnv(g.ksm.b[AGX_KSM_B_PBD].va, 0x400));
        fprintf(fp, "run %u: cfg %016llx\n", flagged, (unsigned long long)fnv(&g.rnd.cfg, sizeof g.rnd.cfg));
    }
    if (fp != NULL)
        fclose(fp);
    f.clock_on = 0;
    f.clock_ticks = 0;
    script = SCRIPT_NONE;
}

/* ---- CHAIN stage 1 (RE-ANSWER-PERFPIPE.md section 2, steps 1-8): the passes of a blob kicked one after the other, one wait ----
 * The device's own instance (g.rnd) gets 8 pass slots once (agx_rnd_chain_alloc, as agx_rnd_alloc does for a context's instance) and the blobs go through the process path (agx_gpu_submit_render_proc), the only one
 * the chained branch takes. The scripted firmware stamps the LAST pass's values when the host waits, as the real one would have written them in order. */
static struct agx_rnd_chain chain_saved;
static uint64_t kq_w(const uint8_t *e, unsigned off)
{
    uint64_t v;

    memcpy(&v, e + off, 8);
    return v;
}

static const uint8_t *kq_entry(unsigned which, uint64_t ts)
{
    return (const uint8_t *)g.rnd.b[which ? AGX_RB_KQ_3D : AGX_RB_KQ_TA].va + (ts & 0xff) * AGX_KSM_ENTRY_BYTES;
}

/* slots n of the 8 allocated, queues to be registered again (the slot records are bound in the registration), ChainPasses on */
static void chain_arm(unsigned n)
{
    ensure_boot();
    if (chain_saved.n == 0) {
        const agx_status cst = agx_rnd_chain_alloc(&g.dev, &g.mm, &g.ksm, &g.rnd, AGX_RND_CHAIN_SLOTS, AGX_RND_CHAIN_ID0);

        if (cst != AGX_OK)
            fprintf(stderr, "chain_alloc: %d, log: %s\n", (int)cst, strstr(logtext, "agx: chain") != NULL ? strstr(logtext, "agx: chain") : "(none)");
        CHECK_EQ(cst, AGX_OK);
        chain_saved = g.rnd.chain;
    } else {
        g.rnd.chain = chain_saved;
    }
    g.rnd.chain.n = n;
    g.rnd.chain.cur = 0;
    g.rnd.chain.busy = 0;
    g.chain_passes = n;
    g.rnd.queues = 0;
    g.chain_blobs = g.chain_passes_run = g.chain_aborts = g.chain_busy_refused = 0;
}

/* register the TA / 3D queues (and, with the chain armed, the slots' record 0xf) now, so that the scripted firmware's per-wait events are not spent in the registration */
static void chain_register(void)
{
    uint32_t a = 0, b = 0, c = 0;

    script = SCRIPT_SUBMIT;
    g.rnd.queues = 0;
    CHECK_EQ(agx_gpu_render_queues(&g, 20, &a, &b, &c), AGX_OK);
    CHECK(g.rnd.queues);
}

static void chain_off(void)
{
    agx_rnd_slot_select(&g.rnd, 0);
    g.rnd.chain.n = 0;
    g.rnd.chain.cur = 0;
    g.rnd.chain.busy = 0;
    g.chain_passes = 0;
    g.rnd.queues = 0;
    script = SCRIPT_NONE;
}

static void chain_blob(unsigned passes, _Bool chainok)
{
    blob_build(passes);
    if (chainok)
        CHECK_EQ(agx_submit_set_render_flags(blob, blob_len, AGX_SUBMIT_FLAGS_CHAINOK), 0);
}

TEST(chain_alloc_gives_every_slot_its_own_seven_buffers_mapped_like_the_instances_and_distinct_hw_buffer_ids) {
    const unsigned bufs[AGX_RND_SLOT_NBUF] = {AGX_RB_TA, AGX_RB_3D, AGX_RB_PMS, AGX_RB_PML, AGX_RB_RTM, AGX_RB_STREAM, AGX_RB_CSW};
    struct agx_ksm_buf own[AGX_RB_COUNT];

    chain_arm(8);
    memcpy(own, g.rnd.b, sizeof own);
    CHECK_EQ(g.rnd.chain.n, 8u);
    CHECK_EQ(g.rnd.chain.s[0].hwid, (uint32_t)(g.rnd.cfg.set[AGX_RK_PM_PAGES] ? g.rnd.cfg.v[AGX_RK_PM_PAGES] : 0));
    for (unsigned s = 1; s < 8; s++) {
        CHECK_EQ(agx_rnd_chain_hwid(&g.rnd, s), AGX_RND_CHAIN_ID0 + s - 1u);
        CHECK_EQ(agx_rnd_chain_slot_of(&g.rnd, AGX_RND_CHAIN_ID0 + s - 1u), (int)s);
        for (unsigned j = 0; j < AGX_RND_SLOT_NBUF; j++) {
            const struct agx_ksm_buf *b = &g.rnd.chain.s[s].b[j];

            CHECK(b->va != NULL && b->fwva != 0 && b->gpu != 0 && b->bytes == agx_rnd_buf_bytes(&g.rnd.cfg, bufs[j]));
            CHECK(b->gpu >= own[AGX_RB_OPB].gpu + own[AGX_RB_OPB].bytes); /* behind the instance's last buffer */
            CHECK((b->gpu & 0xffff) == 0 && (b->fwva & 0x3fff) == 0);
            for (unsigned t = 0; t < s; t++)
                for (unsigned k = 0; k < AGX_RND_SLOT_NBUF; k++) { /* no two slots share memory, a VA or a firmware VA */
                    const struct agx_ksm_buf *o = &g.rnd.chain.s[t].b[k];

                    CHECK(o->va != b->va && o->gpu != b->gpu && o->fwva != b->fwva);
                    CHECK(b->gpu + b->bytes <= o->gpu || o->gpu + o->bytes <= b->gpu);
                }
            for (unsigned k = 0; k < AGX_RB_COUNT; k++) /* nor with a buffer the instance already had */
                CHECK(own[k].va != b->va && (b->gpu + b->bytes <= own[k].gpu || own[k].gpu + own[k].bytes <= b->gpu));
        }
    }
    CHECK_EQ(agx_rnd_chain_slot_of(&g.rnd, 0xdead), -1);
    /* select swaps exactly the seven buffers and the lay words, and back */
    agx_rnd_slot_select(&g.rnd, 3);
    CHECK_EQ(g.rnd.chain.cur, 3u);
    for (unsigned j = 0; j < AGX_RND_SLOT_NBUF; j++) {
        CHECK(g.rnd.b[bufs[j]].va == g.rnd.chain.s[3].b[j].va);
        CHECK_EQ(g.rnd.lay.gpu[bufs[j]], g.rnd.chain.s[3].b[j].gpu);
        CHECK_EQ(g.rnd.lay.fw[bufs[j]], g.rnd.chain.s[3].b[j].fwva);
    }
    for (unsigned k = 0; k < AGX_RB_COUNT; k++) {
        _Bool slotbuf = 0;

        for (unsigned j = 0; j < AGX_RND_SLOT_NBUF; j++)
            slotbuf |= bufs[j] == k;
        if (!slotbuf)
            CHECK(g.rnd.b[k].va == own[k].va && g.rnd.lay.gpu[k] == own[k].gpu); /* the shared ones stay */
    }
    CHECK(agx_rnd_slot_buf_of(&g.rnd, 3, AGX_RB_PMS) == &g.rnd.b[AGX_RB_PMS]);
    CHECK(agx_rnd_slot_buf_of(&g.rnd, 0, AGX_RB_PMS) == &g.rnd.chain.s[0].b[2]);
    CHECK(agx_rnd_slot_buf_of(&g.rnd, 1, AGX_RB_PMB) == NULL);
    agx_rnd_slot_select(&g.rnd, 0);
    CHECK(memcmp(g.rnd.b, own, sizeof own) == 0);
    /* the HW-buffer ID ranges: contexts 1 + slot stay below 32, the extra slots of context slot k start at 32 + 7k, all <= 0x7e, and a context that cannot have all of them gets fewer */
    CHECK_EQ(agx_rnd_chain_id_extra0(0), 32u);
    CHECK_EQ(agx_rnd_chain_id_extra0(1), 39u);
    CHECK_EQ(agx_rnd_chain_slots_for(0, 8), 8u);
    CHECK_EQ(agx_rnd_chain_slots_for(5, 99), 8u);
    CHECK_EQ(agx_rnd_chain_slots_for(0, 1), 1u);
    CHECK_EQ(agx_rnd_chain_slots_for(0, 0), 1u);
    for (unsigned k = 0; k < AGX_RND_S6_SLOTS; k++) {
        const unsigned n = agx_rnd_chain_slots_for(k, 8);

        CHECK(n >= 1 && n <= 8);
        CHECK(n == 1 || agx_rnd_chain_id_extra0(k) + n - 2u <= AGX_RND_CHAIN_ID_MAX);
        for (unsigned j = 0; j < k; j++) { /* no two contexts share an extra ID, none takes a context's own */
            const unsigned m = agx_rnd_chain_slots_for(j, 8);

            for (unsigned a = 1; a < n; a++)
                for (unsigned b = 1; b < m; b++)
                    CHECK(agx_rnd_chain_id_extra0(k) + a != agx_rnd_chain_id_extra0(j) + b);
        }
        for (unsigned a = 1; a < n; a++)
            CHECK(agx_rnd_chain_id_extra0(k) + a - 1u >= 32u);
    }
    CHECK_EQ(agx_rnd_chain_slots_for(12, 8), 8u);   /* 32 + 84 = 116 .. 122 */
    CHECK_EQ(agx_rnd_chain_slots_for(13, 8), 5u);   /* 123 .. 126 only: 4 extras */
    CHECK_EQ(agx_rnd_chain_slots_for(13, 8), 1u + (AGX_RND_CHAIN_ID_MAX - (AGX_RND_CHAIN_ID0 + 13u * 7u) + 1u));
    CHECK_EQ(agx_rnd_chain_slots_for(14, 8), 1u);
    chain_off();
}

TEST(chain_a_three_pass_blob_kicks_three_slots_without_waiting_in_between_and_waits_once) {
    struct agx_gpu_submit_res r;
    agx_submit_limits l = limits();
    uint32_t j0;
    uint64_t ta0, d0;
    _Bool prev;
    const uint32_t qta = knob_q(AGX_RK_Q_TA), q3d = knob_q(AGX_RK_Q_3D);

    proc_ctx();
    proc_vm(1);
    CHECK_EQ(agx_rnd_cfg_set(&g.rnd.cfg, AGX_RK_UMA_ST, 3), AGX_OK); /* both pool stand-ins (the driver's default is the TA's only); captured as the instance's knobs by the first process submission */
    chain_arm(8);
    chain_blob(3, 1);
    j0 = g.rnd.job_n;
    ta0 = g.rnd.ts[0];
    d0 = g.rnd.ts[1];
    prev = g.rnd.have_prev3d;
    CHECK_EQ(agx_gpu_submit_render_proc(&g, NULL, &pvm, cache_cb, NULL, blob, blob_len, &l, 20, &r), AGX_OK);
    CHECK_EQ(r.why, AGX_SUBMIT_WHY_NONE);
    CHECK_EQ(r.passes, 3u);
    CHECK_EQ(r.passes_done, 3u);
    CHECK(r.job.sent && r.job.done && !r.latched_now && !g.partial_latched);
    CHECK(cache_calls[0] == 1 && cache_calls[1] == 1); /* one clean before the first kick, one invalidate after the last stamp: the cache phases are per blob */
    CHECK_EQ(g.chain_blobs, 1u);
    CHECK_EQ(g.chain_passes_run, 3u);
    CHECK_EQ(g.chain_aborts, 0u);
    CHECK_EQ(g.rnd.job_n, j0 + 3);
    CHECK_EQ(g.rnd.ts[0], ta0 + 3);
    CHECK_EQ(g.rnd.ts[1], d0 + 3);
    CHECK_EQ(g.rnd.chain.cur, 0u);
    CHECK_EQ(g.rnd.chain.busy, 0u); /* the last 3D stamp proves them all: every slot is free again */
    CHECK_EQ(g.rnd.val_ta, 0x5a5a1000u + 2 * (j0 + 3));
    CHECK_EQ(g.rnd.val_3d, 0x5a5a1000u + 2 * (j0 + 3) + 1);
    CHECK(!g.rnd.cfg.set[AGX_RK_DEP_TA]); /* the knobs the pass derived are gone again */
    for (unsigned t = 0; t < 3; t++) {
        const uint8_t *ta = kq_entry(0, ta0 + t), *d3 = kq_entry(1, d0 + t);
        const struct agx_ksm_buf *tab = agx_rnd_slot_buf_of(&g.rnd, t, AGX_RB_TA), *d3b = agx_rnd_slot_buf_of(&g.rnd, t, AGX_RB_3D), *pms = agx_rnd_slot_buf_of(&g.rnd, t, AGX_RB_PMS);
        const uint32_t id = agx_rnd_chain_hwid(&g.rnd, t);
        uint32_t w;

        CHECK_EQ(kq_w(ta, 0) >> 2 & 0xffffffffffull, ta0 + t);
        CHECK_EQ(kq_w(d3, 0) >> 2 & 0xffffffffffull, d0 + t);
        CHECK_EQ(kq_w(ta, 0) >> 42 & 0x7f, qta);
        CHECK_EQ(kq_w(d3, 0) >> 42 & 0x7f, q3d);
        CHECK_EQ(kq_w(ta, 0) & 3, 0u); /* run, not skip */
        CHECK_EQ(kq_w(ta, 0x10), tab->fwva); /* each kick names its own slot's record */
        CHECK_EQ(kq_w(d3, 0x10), d3b->fwva);
        /* parents: TA <- previous 3D (type 1) and its own previous TA; 3D <- its TA and its own previous 3D */
        if (t == 0 && !prev) {
            CHECK_EQ(kq_w(ta, 0x20), 1u);
            CHECK_EQ(kq_w(ta, 0x28), (ta0 - 1) | (uint64_t)qta << 40);
        } else {
            CHECK_EQ(kq_w(ta, 0x20), 3u);
            CHECK_EQ(kq_w(ta, 0x28), (d0 + t - 1) | (uint64_t)q3d << 40);
            CHECK_EQ(kq_w(ta, 0x30), (ta0 + t - 1) | (uint64_t)qta << 40);
            CHECK_EQ(kq_w(ta, 0x180), 1u | 1u << 2); /* both type 1: the value proven on hardware for 3D <- TA, and what stage 0a showed accepted */
        }
        CHECK_EQ(kq_w(d3, 0x20), 3u);
        CHECK_EQ(kq_w(d3, 0x28), (ta0 + t) | (uint64_t)qta << 40);
        CHECK_EQ(kq_w(d3, 0x30), (d0 + t - 1) | (uint64_t)q3d << 40);
        CHECK_EQ(kq_w(d3, 0x180), (uint64_t)(agx_rnd_knob_default(AGX_RK_DEPT_3D) & 3) | (uint64_t)(agx_rnd_knob_default(AGX_RK_DEPT_3D_OWN) & 3) << 2);
        /* TA_PAIR: the TA record names the 3D kick of the SAME pass (the recovery walk of every in-flight TA entry) */
        CHECK_EQ(kq_w(tab->va, 0x79c) & 0xffffffffull, q3d);
        CHECK_EQ(kq_w(tab->va, 0x7a8) & 0xffffffffffull, d0 + t);
        /* HW-buffer ID: the record, S1+0xc and the PB descriptor of THIS id */
        memcpy(&w, (const uint8_t *)tab->va + 0x18, 4);
        CHECK_EQ(w, id);
        memcpy(&w, (const uint8_t *)pms->va + AGX_RND_PM_S1 + 0xc, 4);
        CHECK_EQ(w, id);
        /* SECRF Fix A in every slot: both stand-ins (UMA_ST 3, set below) carry the "flush pending" preset */
        memcpy(&w, (const uint8_t *)pms->va + AGX_RND_PM_UMAST + 0x64, 4);
        CHECK_EQ(w, 1u);
        memcpy(&w, (const uint8_t *)pms->va + AGX_RND_PM_UMAST3 + 0x64, 4);
        CHECK_EQ(w, 1u);
        CHECK_EQ(g.rnd.chain.s[t].val_3d, 0x5a5a1000u + 2 * (j0 + t + 1) + 1);
        CHECK_EQ(g.rnd.chain.s[t].val_ta, 0x5a5a1000u + 2 * (j0 + t + 1));
    }
    { /* distinct PB descriptor entries, one per HW-buffer ID, each naming that slot's page list */
        const uint32_t *pbd = (const uint32_t *)g.ksm.b[AGX_KSM_B_PBD].va;

        for (unsigned t = 0; t < 3; t++) {
            const uint32_t *e = pbd + 4 * agx_rnd_chain_hwid(&g.rnd, t);
            const uint8_t *s1 = (const uint8_t *)agx_rnd_slot_buf_of(&g.rnd, t, AGX_RB_PMS)->va + AGX_RND_PM_S1;
            uint64_t a = kq_w(s1, 0x28);
            uint32_t want[4] = {0, 0, 0, 0}, cnt;
            static const uint32_t ring0[4] = {0, 0, 0, 0};

            memcpy(&cnt, s1 + 0x34, 4);
            agx_rnd_pbd_entry(a, cnt, ring0, want); /* the entry of THIS slot's page list and count, as loadPBDesc builds it (a fresh manager: ring words 0) */
            CHECK(e[0] != 0 || e[1] != 0);
            CHECK_EQ(e[0], want[0]);
            CHECK_EQ(e[1], want[1]);
            for (unsigned u = 0; u < t; u++) {
                const uint32_t *o = pbd + 4 * agx_rnd_chain_hwid(&g.rnd, u);

                CHECK(memcmp(e, o, 16) != 0);
            }
        }
    }
    { /* the channel's record 0xf of every extra slot: its PM state and its ID (the firmware's per-ID table, which the recovery walk reads) */
        const uint8_t *ch = (const uint8_t *)g.rnd.b[AGX_RB_CH_TA].va;

        for (unsigned s = 1; s < 8; s++) {
            const uint8_t *cf = ch + AGX_RND_SLOT_CFG_OFF + 0x100 * (s - 1);
            uint32_t w;

            CHECK_EQ(kq_w(cf, 0x6e), g.rnd.chain.s[s].b[2].fwva + AGX_RND_PM_S1);
            memcpy(&w, cf + 0x7e, 4);
            CHECK_EQ(w, agx_rnd_chain_hwid(&g.rnd, s));
        }
    }
    chain_off();
}

TEST(chain_replay_test_knob_turns_a_one_pass_blob_into_n_chained_passes_and_the_fault_knob_marks_pass_k_of_the_next_chain) {
    struct agx_gpu_submit_res r;
    agx_submit_limits l = limits();
    uint8_t one[AGX_SUBMIT_PRIV_MAX];
    size_t one_len;

    proc_ctx();
    proc_vm(1);
    CHECK_EQ(agx_rnd_cfg_set(&g.rnd.cfg, AGX_RK_UMA_ST, 3), AGX_OK);
    chain_arm(8);
    blob_build(1);
    memcpy(one, blob, blob_len);
    one_len = blob_len;
    /* knob off: the one-pass blob runs as it is, serially */
    CHECK_EQ(agx_gpu_submit_render_proc(&g, NULL, &pvm, cache_cb, NULL, one, one_len, &l, 20, &r), AGX_OK);
    CHECK_EQ(r.passes, 1u);
    CHECK_EQ(g.chain_blobs, 0u);
    CHECK_EQ(g.chain_rep_blobs, 0u);
    /* ChainReplay 4, no CHAINOK from the sender: four chained passes, the image path unchanged */
    g.chain_replay = 4;
    chain_register();
    CHECK_EQ(agx_gpu_submit_render_proc(&g, NULL, &pvm, cache_cb, NULL, one, one_len, &l, 20, &r), AGX_OK);
    CHECK_EQ(r.passes, 4u);
    CHECK_EQ(r.passes_done, 4u);
    CHECK_EQ(g.chain_blobs, 1u);
    CHECK_EQ(g.chain_passes_run, 4u);
    CHECK_EQ(g.chain_rep_blobs, 1u);
    /* the same with ChainPasses 1: the same four passes, one at a time */
    g.chain_passes = 1;
    CHECK_EQ(agx_gpu_submit_render_proc(&g, NULL, &pvm, cache_cb, NULL, one, one_len, &l, 20, &r), AGX_OK);
    CHECK_EQ(r.passes, 4u);
    CHECK_EQ(r.passes_done, 4u);
    CHECK_EQ(g.chain_blobs, 1u);
    CHECK_EQ(g.chain_rep_blobs, 2u);
    g.chain_passes = 8;
    /* more copies than slots: the blob is left alone */
    g.rnd.chain.n = 3;
    CHECK_EQ(agx_gpu_submit_render_proc(&g, NULL, &pvm, cache_cb, NULL, one, one_len, &l, 20, &r), AGX_OK);
    CHECK_EQ(r.passes, 1u);
    g.rnd.chain.n = 8;
    /* the fault knob: pass 2 of the next 4-pass chain gets the slot's own PMS page as its VDM stream VA, one shot (the scripted firmware does not fault: the chain itself runs as before) */
    g.chain_rep_fault = 2;
    chain_register();
    CHECK_EQ(agx_gpu_submit_render_proc(&g, NULL, &pvm, cache_cb, NULL, one, one_len, &l, 20, &r), AGX_OK);
    CHECK_EQ(r.passes, 4u);
    CHECK_EQ(g.chain_rep_fault, 0u);
    CHECK(strstr(logtext, "ChainReplayFault: pass 2 of this chain gets the VDM stream VA") != NULL);
    g.chain_replay = 0;
    chain_off();
}

TEST(chain_off_or_no_chainok_or_too_many_passes_runs_the_blob_one_pass_at_a_time_as_before) {
    struct agx_gpu_submit_res r;
    agx_submit_limits l = limits();
    uint32_t j0;
    uint64_t ta0;

    proc_ctx();
    proc_vm(1);
    chain_arm(4);
    /* ChainPasses 0: the flag is ignored */
    g.chain_passes = 0;
    chain_blob(3, 1);
    j0 = g.rnd.job_n;
    ta0 = g.rnd.ts[0];
    CHECK_EQ(agx_gpu_submit_render_proc(&g, NULL, &pvm, cache_cb, NULL, blob, blob_len, &l, 20, &r), AGX_OK);
    CHECK_EQ(r.passes_done, 3u);
    CHECK_EQ(g.chain_blobs, 0u);
    CHECK_EQ(g.rnd.job_n, j0 + 3);
    for (unsigned t = 0; t < 3; t++) { /* the serial TA entry: its own previous TA only, no DEP_TA parent */
        CHECK_EQ(kq_w(kq_entry(0, ta0 + t), 0x20), 1u);
        CHECK_EQ(kq_w(kq_entry(0, ta0 + t), 0x10), g.rnd.chain.s[0].b[0].fwva); /* every pass in slot 0 = the instance's own record page */
    }
    /* ChainPasses on, no CHAINOK */
    g.chain_passes = 4;
    chain_blob(3, 0);
    CHECK_EQ(agx_gpu_submit_render_proc(&g, NULL, &pvm, cache_cb, NULL, blob, blob_len, &l, 20, &r), AGX_OK);
    CHECK_EQ(g.chain_blobs, 0u);
    /* more passes than slots */
    chain_blob(5, 1);
    CHECK_EQ(agx_gpu_submit_render_proc(&g, NULL, &pvm, cache_cb, NULL, blob, blob_len, &l, 20, &r), AGX_OK);
    CHECK_EQ(r.passes_done, 5u);
    CHECK_EQ(g.chain_blobs, 0u);
    /* one pass */
    chain_blob(1, 1);
    CHECK_EQ(agx_gpu_submit_render_proc(&g, NULL, &pvm, cache_cb, NULL, blob, blob_len, &l, 20, &r), AGX_OK);
    CHECK_EQ(g.chain_blobs, 0u);
    /* a busy slot (a kick that may still be in the ring): serial, counted */
    g.rnd.chain.busy = 2;
    chain_blob(3, 1);
    CHECK_EQ(agx_gpu_submit_render_proc(&g, NULL, &pvm, cache_cb, NULL, blob, blob_len, &l, 20, &r), AGX_OK);
    CHECK_EQ(g.chain_blobs, 0u);
    CHECK_EQ(g.chain_busy_refused, 1u);
    CHECK_EQ(agx_rnd_prepare_slot(&g.dev, &g.ksm, &g.rnd, 2, 1, 1), AGX_EAGAIN); /* never re-prepared while busy */
    /* a growth fallback instance */
    g.rnd.chain.busy = 0;
    g.rnd.grow_fallback = 1;
    CHECK_EQ(agx_gpu_submit_render_proc(&g, NULL, &pvm, cache_cb, NULL, blob, blob_len, &l, 20, &r), AGX_OK);
    CHECK_EQ(g.chain_blobs, 0u);
    g.rnd.grow_fallback = 0;
    chain_off();
}

TEST(chain_validates_every_pass_before_the_first_kick_a_bad_pass_two_kicks_nothing) {
    struct agx_gpu_submit_res r;
    agx_submit_limits l = limits();
    uint32_t j0;
    uint64_t ta0, d0;

    proc_ctx();
    proc_vm(1);
    chain_arm(8);
    chain_blob(3, 1);
    patch32(REC(2) + offsetof(agx_cmd_render, shaders) + offsetof(agx_va_range, size), 0x8000); /* runs past the staged segment: pass 2 is refused */
    j0 = g.rnd.job_n;
    ta0 = g.rnd.ts[0];
    d0 = g.rnd.ts[1];
    log_reset();
    CHECK_EQ(agx_gpu_submit_render_proc(&g, NULL, &pvm, cache_cb, NULL, blob, blob_len, &l, 20, &r), AGX_EINVAL);
    CHECK_EQ(r.why, AGX_SUBMIT_WHY_RANGE);
    CHECK_EQ(r.failed_pass, 2u);
    CHECK_EQ(r.passes_done, 0u);
    CHECK(!r.job.sent && !r.latched_now && !g.partial_latched);
    CHECK_EQ(g.rnd.job_n, j0); /* no pass was kicked: not one job number, TS or slot was used */
    CHECK_EQ(g.rnd.ts[0], ta0);
    CHECK_EQ(g.rnd.ts[1], d0);
    CHECK_EQ(g.rnd.chain.busy, 0u);
    CHECK_EQ(g.chain_blobs, 0u);
    CHECK(strstr(logtext, "pass 2 refused") != NULL);
    for (unsigned t = 0; t < 3; t++) /* the slots' record pages were never written: the kick entries of these TS are the ones of earlier jobs or empty, not this blob's */
        CHECK(kq_w(kq_entry(0, ta0 + t), 0x10) != g.rnd.chain.s[t].b[0].fwva || t == 0);
    chain_off();
}

TEST(chain_a_partial_render_in_any_slot_is_a_latch_with_the_slot_named_never_a_rerun_or_a_level_1_recovery) {
    struct agx_gpu_submit_res r;
    agx_submit_limits l = limits();
    uint32_t j0;
    const struct agx_ksm_buf *pms1;

    proc_ctx();
    proc_vm(1);
    chain_arm(8);
    chain_blob(3, 1);
    j0 = g.rnd.job_n;
    recoveries = 0;
    pms1 = &g.rnd.chain.s[1].b[2];
    /* the scripted firmware writes the indicators of slot 0 only (inject_*); slot 1's are set by hand before the wait, as the real firmware wrote them during the pass */
    *(volatile uint32_t *)((uint8_t *)pms1->va + AGX_RND_PM_S1 + 0x70) = 0; /* cleared by prepare; set below through a hook */
    inject_s1_70 = 0;
    submit_hang = 0;
    chain_slot_inject = 1; /* the scripted firmware sets S1+0x70 = 2 in slot 1 */
    log_reset();
    CHECK_EQ(agx_gpu_submit_render_proc(&g, NULL, &pvm, cache_cb, NULL, blob, blob_len, &l, 20, &r), AGX_EIO);
    chain_slot_inject = 0;
    CHECK(r.job.done);
    CHECK(r.latched_now && g.partial_latched && g.latch_pm);
    CHECK_EQ(r.why, AGX_SUBMIT_WHY_PARTIAL);
    CHECK_EQ(r.failed_pass, 1u);
    CHECK_EQ(r.s1_70, 2u);
    CHECK_EQ(r.recoveries, 0u); /* no level-1 recovery inside a chain: the first TA after a partial render hangs without one and it is already queued: the latch ends it */
    CHECK_EQ(recoveries, 0u);
    CHECK(!r.grow_rerun);
    CHECK_EQ(g.rnd.job_n, j0 + 3); /* all three passes were kicked before anything could be known */
    CHECK_EQ(g.chain_aborts, 1u);
    CHECK_EQ(g.rnd.chain.busy, 0u); /* their stamps were all reached: the slots are free */
    CHECK(strstr(logtext, "partial render inside a chain") != NULL && strstr(logtext, "chain_aborts 1") != NULL);
    later_submission_is_refused(&l);
    g.partial_latched = g.latch_pm = 0;
    chain_off();
}

TEST(chain_a_refused_growth_in_a_chain_latches_and_never_reruns_with_growth_off) {
    struct agx_gpu_submit_res r;
    agx_submit_limits l = limits();
    const unsigned blocks = (unsigned)(g.rnd.allocated ? g.rnd.b[AGX_RB_PMB].bytes / 0x80000u : 0);

    ensure_boot();
    submit_expose = blocks - 2; /* a pool of 2 */
    submit_ctx(0);
    submit_expose = 0;
    CHECK_EQ(agx_rnd_replay_off(&g.dev, &g.mm, &g.rnd), AGX_OK);
    g.rnd.rpl.ext_pre_ok = 0;
    g.rnd.grow_fallback = 0;
    g.rnd.exposed = 0;
    proc_vm(1);
    chain_arm(8);
    chain_register();
    chain_blob(2, 1);
    ev6_during_job = 3; /* the third request finds no block left */
    log_reset();
    CHECK_EQ(agx_gpu_submit_render_proc(&g, NULL, &pvm, cache_cb, NULL, blob, blob_len, &l, 20, &r), AGX_EIO);
    CHECK(r.latched_now && g.partial_latched && r.grow_refused);
    CHECK_EQ(r.why, AGX_SUBMIT_WHY_GROW_REFUSED);
    CHECK(!r.grow_rerun && !g.rnd.grow_fallback); /* no "rerun with growth off" inside a chain */
    CHECK_EQ(r.recoveries, 0u);
    CHECK_EQ(g.chain_aborts, 1u);
    CHECK(strstr(logtext, "refused inside a chain") != NULL);
    g.partial_latched = g.latch_pm = 0;
    script = SCRIPT_NONE;
    chain_off();
}

TEST(chain_an_event_6_names_the_hw_buffer_id_of_its_pass_and_lists_the_block_in_that_slots_page_list) {
    struct agx_gpu_submit_res r;
    agx_submit_limits l = limits();
    const unsigned blocks = (unsigned)(g.rnd.allocated ? g.rnd.b[AGX_RB_PMB].bytes / 0x80000u : 0);
    uint32_t w0;
    struct agx_chan_ring *dc;

    ensure_boot();
    submit_expose = blocks - 2;
    submit_ctx(0);
    submit_expose = 0;
    CHECK_EQ(agx_rnd_replay_off(&g.dev, &g.mm, &g.rnd), AGX_OK);
    g.rnd.rpl.ext_pre_ok = 0;
    g.rnd.grow_fallback = 0;
    g.rnd.exposed = 0;
    proc_vm(1);
    chain_arm(8);
    chain_register();
    chain_blob(3, 1);
    dc = &g.chans.ring[AGX_CHAN_RING_DEVCTL(0)];
    w0 = dc->hdr->write;
    g.fwr.memreq[0] = 6;
    g.fwr.memreq[2] = AGX_RND_CHAIN_ID0 + 1; /* slot 2's HW-buffer ID: dword 2 of the request */
    for (unsigned q = 0; q < AGX_FWR_MEMREQ_Q; q++) {
        g.fwr.memreq_q[q][0] = 6;
        g.fwr.memreq_q[q][2] = AGX_RND_CHAIN_ID0 + 1;
    }
    ev6_during_job = 1;
    CHECK_EQ(agx_gpu_submit_render_proc(&g, NULL, &pvm, cache_cb, NULL, blob, blob_len, &l, 20, &r), AGX_OK);
    CHECK(r.job.done && !r.latched_now && !g.partial_latched);
    CHECK_EQ(dc->hdr->write, w0 + 1); /* one devctl 8 reply */
    CHECK_EQ(g.rnd.chain.s[2].exposed, blocks - 1u); /* slot 2's list got the block, the others' did not */
    CHECK_EQ(g.rnd.chain.s[1].exposed, 0u);
    CHECK_EQ(g.rnd.chain.s[0].exposed, 0u);
    CHECK_EQ(g.rnd.chain.cur, 0u);
    g.fwr.memreq[2] = 0;
    for (unsigned q = 0; q < AGX_FWR_MEMREQ_Q; q++)
        g.fwr.memreq_q[q][2] = 0;
    script = SCRIPT_NONE;
    chain_off();
}

/* the extra owner lookup of the multi-instance event service: the ID of an extra slot finds its instance and slot */
TEST(chain_pick_owner_slot_finds_the_instance_and_the_slot_of_an_extra_id) {
    static struct agx_gpu_rctx a, b;
    struct agx_gpu_rctx *rc[2] = {&a, &b};
    unsigned slot = 99;

    memset(&a, 0, sizeof a);
    memset(&b, 0, sizeof b);
    a.hwbuf = 1;
    b.hwbuf = 2;
    CHECK_EQ(agx_gpu_rctx_pick_owner_slot(2, rc, 2, &slot), 1);
    CHECK_EQ(slot, 0u);
    CHECK_EQ(agx_gpu_rctx_pick_owner(1, rc, 2), 0);
    CHECK_EQ(agx_gpu_rctx_pick_owner_slot(AGX_RND_CHAIN_ID0, rc, 2, &slot), -1); /* no chain: unowned */
    a.rnd.chain.n = 4;
    a.rnd.chain.id_extra0 = agx_rnd_chain_id_extra0(0);
    b.rnd.chain.n = 3;
    b.rnd.chain.id_extra0 = agx_rnd_chain_id_extra0(1);
    CHECK_EQ(agx_gpu_rctx_pick_owner_slot(AGX_RND_CHAIN_ID0 + 2, rc, 2, &slot), 0);
    CHECK_EQ(slot, 3u);
    CHECK_EQ(agx_gpu_rctx_pick_owner_slot(agx_rnd_chain_id_extra0(1) + 1, rc, 2, &slot), 1);
    CHECK_EQ(slot, 2u);
    CHECK_EQ(agx_gpu_rctx_pick_owner_slot(agx_rnd_chain_id_extra0(1) + 2, rc, 2, &slot), -1); /* beyond b's 3 slots (IDs +0, +1) */
    CHECK_EQ(agx_gpu_rctx_pick_owner(AGX_RND_CHAIN_ID0, rc, 2), 0);
}

TEST(chain_a_hung_chain_is_a_hang_latch_names_the_first_slot_not_reached_and_the_recovery_walk_finds_every_kick_entry_then_frees_the_slots) {
    struct agx_gpu_submit_res r;
    struct agx_gpu_hang_res h;
    agx_submit_limits l = limits();
    uint32_t j0;
    uint64_t ta0, d0;

    proc_ctx();
    proc_vm(1);
    chain_arm(8);
    chain_blob(4, 1);
    j0 = g.rnd.job_n;
    ta0 = g.rnd.ts[0];
    d0 = g.rnd.ts[1];
    submit_hang = 1; /* no stamps at all: pass 0 is the first one not reached */
    CHECK_EQ(agx_gpu_submit_render_proc(&g, NULL, &pvm, cache_cb, NULL, blob, blob_len, &l, 20, &r), AGX_ETIMEDOUT);
    CHECK_EQ(r.why, AGX_SUBMIT_WHY_HUNG);
    CHECK_EQ(r.failed_pass, 0u);
    CHECK_EQ(r.passes_done, 0u);
    CHECK(r.latched_now && g.partial_latched && g.latch_hung);
    CHECK_EQ(g.rnd.job_n, j0 + 4);
    CHECK_EQ(g.rnd.chain.busy, 0xfu); /* four kicks that may still be in the ring: not free */
    CHECK_EQ(g.rnd.chain.cur, 0u);
    CHECK_EQ(g.chain_aborts, 1u);
    CHECK(strstr(logtext, "did not finish") != NULL);
    later_submission_is_refused(&l);
    CHECK_EQ(g.rnd.chain.busy, 0xfu); /* a refused later submission touched no slot */
    /* the TDR recovery: the firmware's walk reads every pending kick entry of both queues (a missing record pointer is the data abort of agx-int-110) */
    submit_hang = 0;
    fw_stops = 1;
    fw_walks = 1;
    fw_crashed = 0;
    fw_walked = 0;
    fw_walk_first[0] = ta0;
    fw_walk_first[1] = d0;
    recoveries = 0;
    recover_cycles = 1;
    agx_gpu_hang_recover(&g, NULL, &h);
    CHECK(h.recovered && h.latch_cleared && h.rc == 0);
    CHECK(!fw_crashed);
    CHECK_EQ(fw_walked, 8u); /* 4 TA + 4 3D entries, every one with a record pointer */
    CHECK_EQ(g.rnd.chain.busy, 0u); /* the completed recovery ended every kick: the slots may be prepared again */
    fw_walks = 0;
    fw_stops = 0;
    /* and the next chain runs, with the slot records bound again by the queue registration */
    g.rnd.queues = 0;
    script = SCRIPT_SUBMIT;
    CHECK_EQ(agx_gpu_submit_render_proc(&g, NULL, &pvm, cache_cb, NULL, blob, blob_len, &l, 20, &r), AGX_OK);
    CHECK_EQ(r.passes_done, 4u);
    CHECK_EQ(g.chain_blobs, 2u);
    chain_off();
}

/* CHAIN1-REVIEW guard: agx_rnd_prepare_slot sets r->cfg's PM_PAGES to each pass's slot ID; the process path puts cfg_pre back at the end of the submission, so the queue registration after a level-2 recovery
 * (submit_on_current, before the pass checks) binds slot 0's PB state under slot 0's own ID and each extra slot under its own. If that restore ever moved, ID 1 + context slot would not be bound again and the last
 * slot's ID would be bound twice (the recovery walk reads the per-ID table of every ID in use: an empty entry is the FAR 0x14 crash) */
TEST(chain_review_the_queue_registration_after_a_chain_binds_every_slot_under_its_own_id) {
    struct agx_gpu_submit_res r;
    agx_submit_limits l = limits();
    const uint8_t *p;
    uint32_t id;

    proc_ctx();
    proc_vm(1);
    chain_arm(8);
    chain_blob(3, 1);
    CHECK_EQ(agx_gpu_submit_render_proc(&g, NULL, &pvm, cache_cb, NULL, blob, blob_len, &l, 20, &r), AGX_OK);
    CHECK_EQ(r.passes_done, 3u);
    CHECK_EQ(g.rnd.chain.cur, 0u);
    /* the registration a dropped queue pair gets at the next submission, with r->cfg as the chain left it */
    script = SCRIPT_SUBMIT;
    g.rnd.queues = 0;
    CHECK_EQ(agx_gpu_render_queues(&g, 20, &(uint32_t){0}, &(uint32_t){0}, &(uint32_t){0}), AGX_OK);
    CHECK(g.rnd.queues && g.rnd.chain.cur == 0);
    p = (const uint8_t *)g.rnd.b[AGX_RB_CH_TA].va;
    memcpy(&id, p + AGX_KSM_PG_CFG + 0x7e, 4);
    CHECK_EQ(id, agx_rnd_chain_hwid(&g.rnd, 0));
    for (unsigned s = 1; s < g.rnd.chain.n; s++) {
        memcpy(&id, p + AGX_RND_SLOT_CFG_OFF + 0x100u * (s - 1u) + 0x7e, 4);
        CHECK_EQ(id, agx_rnd_chain_hwid(&g.rnd, s));
    }
    {
        uint64_t s1;

        memcpy(&s1, p + AGX_KSM_PG_CFG + 0x6e, 8); /* and slot 0's own PB state */
        CHECK_EQ(s1, agx_rnd_slot_buf_of(&g.rnd, 0, AGX_RB_PMS)->fwva + AGX_RND_PM_S1);
    }
    chain_off();
}

TEST(chain_the_slot_record_pushes_of_the_queue_registration_stay_inside_the_channel_array_and_the_off_path_pushes_one_record_per_channel) {
    struct agx_chan_ring *rg = &g.chans.ring[AGX_CHAN_RING_DM(AGX_DM_TA, 0)];
    uint32_t w0, w1;

    ensure_boot();
    chain_off();
    script = SCRIPT_SUBMIT;
    g.rnd.queues = 0;
    w0 = rg->hdr->write;
    CHECK_EQ(agx_gpu_render_queues(&g, 20, &(uint32_t){0}, &(uint32_t){0}, &(uint32_t){0}), AGX_OK);
    w1 = rg->hdr->write;
    CHECK_EQ(w1 - w0, 1u); /* ChainPasses off: the one record 0xf of the TA channel, as before */
    chain_arm(8);
    g.rnd.queues = 0;
    w0 = rg->hdr->write;
    CHECK_EQ(agx_gpu_render_queues(&g, 20, &(uint32_t){0}, &(uint32_t){0}, &(uint32_t){0}), AGX_OK);
    w1 = rg->hdr->write;
    CHECK_EQ(w1 - w0, 8u); /* slot 0's and one per extra slot (PB_BIND: the TA channel only) */
    CHECK(g.rnd.queues && g.rnd.chain.cur == 0);
    chain_off();
}

/* FWREC2 Q1 with slots: the recovery's PB release makes the counters of EVERY slot's PB state consistent (a chained pass whose 3D kick the walk skipped paused that PB's TA queue) */
TEST(chain_the_pb_release_before_a_recovery_ack_covers_the_pb_state_of_every_slot) {
    uint32_t ta = 0, d3 = 0;
    volatile uint32_t *s1[4];

    chain_arm(4);
    for (unsigned s = 0; s < 4; s++)
        s1[s] = (volatile uint32_t *)((uint8_t *)agx_rnd_slot_buf_of(&g.rnd, s, AGX_RB_PMS)->va + AGX_RND_PM_S1);
    for (unsigned s = 0; s < 4; s++) { /* consistent, except slots 0 and 2 (the TA passes done 5, the 3D consumption 2) */
        s1[s][0] = s1[s][0x14 / 4] = 7;
    }
    s1[0][0] = 2;
    s1[0][0x14 / 4] = 5;
    s1[2][0] = 3;
    s1[2][0x14 / 4] = 9;
    CHECK_EQ(agx_rnd_pb_release(&g.dev, &g.rnd, &ta, &d3), 1);
    CHECK_EQ(ta, 5u); /* the outputs are slot 0's words */
    CHECK_EQ(d3, 2u);
    CHECK_EQ(s1[0][0], 5u);
    CHECK_EQ(s1[2][0], 9u); /* slot 2 too */
    CHECK_EQ(s1[1][0], 7u);
    CHECK_EQ(s1[3][0], 7u);
    CHECK_EQ(agx_rnd_pb_release(&g.dev, &g.rnd, &ta, &d3), 0); /* nothing left to do */
    /* the outputs name the first slot that needed a write when slot 0 did not */
    s1[3][0] = 1;
    s1[3][0x14 / 4] = 4;
    CHECK_EQ(agx_rnd_pb_release(&g.dev, &g.rnd, &ta, &d3), 1);
    CHECK_EQ(ta, 4u);
    CHECK_EQ(d3, 1u);
    chain_off();
}

/* LAT4 / JobStamps of a chain: one entry per pass (PERF.md section 13), in pass order, each looked up by its own kick TS */
TEST(chain_jobstamps_and_lat4_take_one_record_per_pass) {
    struct agx_gpu_submit_res r;
    agx_submit_limits l = limits();
    const uint32_t kl0 = g.kick_lat;
    uint64_t n0;

    proc_ctx();
    proc_vm(1);
    chain_arm(8);
    chain_register();
    chain_blob(4, 1);
    g.kick_lat = 3u;
    n0 = g.js.n;
    CHECK_EQ(agx_gpu_submit_render_proc(&g, NULL, &pvm, cache_cb, NULL, blob, blob_len, &l, 20, &r), AGX_OK);
    CHECK_EQ(g.js.n, n0 + 4);
    CHECK_EQ(g.rnd.last_ta_ts, g.rnd.ts[0] - 1); /* the last pass's TS is back where it was */
    CHECK_EQ(g.rnd.last_3d_ts, g.rnd.ts[1] - 1);
    chain_blob(1, 0); /* a plain job: one entry */
    n0 = g.js.n;
    CHECK_EQ(agx_gpu_submit_render_proc(&g, NULL, &pvm, cache_cb, NULL, blob, blob_len, &l, 20, &r), AGX_OK);
    CHECK_EQ(g.js.n, n0 + 1);
    g.kick_lat = kl0;
    script = SCRIPT_NONE;
    chain_off();
}

/* CHAIN stage 1 through the context pool's own create: ChainPasses 4 gives the instance of context slot 5 (a light slot, user context 6) its three extra slots inside that window, its own HW-buffer IDs, and
 * binds their record 0xf in the channel registration; ChainPasses 0 allocates nothing extra */
TEST(chain_rctx_create_allocates_the_slots_inside_the_window_and_binds_their_ids_in_the_registration_and_off_adds_nothing) {
    static struct agx_gpu_rctx rc;
    struct agx_gpu_rctx_res cr;
    const struct agx_gpu_render_policy drv = agx_gpu_render_policy_driver(), pol = agx_gpu_rctx_slot_policy(&drv, 5);
    const unsigned slot = 5, ctx = 6;
    uint64_t lo, hi;

    ensure_boot();
    script = SCRIPT_SUBMIT;
    g.chain_passes = 4;
    log_reset();
    CHECK_EQ(agx_gpu_rctx_create_policy(&g, &rc, slot, ctx, NULL, 20, NULL, &cr, &pol), AGX_OK);
    CHECK(rc.ready && cr.alloc_done && cr.chan_done);
    CHECK_EQ(rc.rnd.chain.n, agx_rnd_chain_slots_for(slot, 4));
    CHECK_EQ(rc.rnd.chain.n, 4u);
    CHECK_EQ(rc.hwbuf, 1u + slot);
    CHECK_EQ(rc.rnd.chain.id_extra0, agx_rnd_chain_id_extra0(slot));
    CHECK_EQ(rc.rnd.chain.s[0].hwid, 1u + slot);
    CHECK_EQ(agx_rnd_chain_hwid(&rc.rnd, 3), agx_rnd_chain_id_extra0(slot) + 2u);
    CHECK_EQ(agx_gpu_rctx_pick_owner_slot(agx_rnd_chain_id_extra0(slot) + 1u, &(struct agx_gpu_rctx *){&rc}, 1, &(unsigned){0}), 0);
    lo = rc.rnd.win6;
    hi = rc.rnd.win6 + agx_rnd_s6_window_bytes(rc.rnd.win6);
    for (unsigned s = 0; s < 4; s++)
        for (unsigned j = 0; j < AGX_RND_SLOT_NBUF; j++) {
            const struct agx_ksm_buf *b = s == 0 ? &rc.rnd.b[agx_rnd_slot_buf(j)] : &rc.rnd.chain.s[s].b[j];

            CHECK(b->va != NULL && b->gpu >= lo && b->gpu + b->bytes <= hi); /* every slot buffer lies in the instance's own window */
        }
    CHECK(strstr(logtext, "agx: chain: 4 slots") != NULL);
    {   /* the registration bound the three extra slots' PM state and IDs after slot 0's */
        const uint8_t *ch = (const uint8_t *)rc.rnd.b[AGX_RB_CH_TA].va;

        for (unsigned s = 1; s < 4; s++) {
            const uint8_t *cf = ch + AGX_RND_SLOT_CFG_OFF + 0x100 * (s - 1);
            uint32_t w;

            CHECK_EQ(kq_w(cf, 0x6e), rc.rnd.chain.s[s].b[2].fwva + AGX_RND_PM_S1);
            memcpy(&w, cf + 0x7e, 4);
            CHECK_EQ(w, agx_rnd_chain_hwid(&rc.rnd, s));
        }
        CHECK_EQ(kq_w(ch + AGX_KSM_PG_CFG, 0x6e), rc.rnd.b[AGX_RB_PMS].fwva + AGX_RND_PM_S1); /* slot 0's record where it always was */
    }
    {   /* a chained blob through that instance (swapped into g->rnd by the submit entry): its slots, its queues, its HW-buffer IDs */
        struct agx_gpu_submit_res r;
        agx_submit_limits l = limits();
        const uint64_t ta0 = rc.rnd.ts[0], d0 = rc.rnd.ts[1];
        const uint32_t j0 = rc.rnd.job_n;

        proc_vm(1);
        chain_blob(3, 1);
        g.chain_passes = 4;
        g.chain_blobs = g.chain_passes_run = g.chain_aborts = g.chain_busy_refused = 0;
        g.partial_latched = 0;
        CHECK_EQ(agx_gpu_submit_render_proc(&g, &rc, &pvm, cache_cb, NULL, blob, blob_len, &l, 20, &r), AGX_OK);
        CHECK_EQ(r.passes_done, 3u);
        CHECK_EQ(g.chain_blobs, 1u);
        CHECK_EQ(rc.rnd.job_n, j0 + 3);
        CHECK_EQ(rc.rnd.ts[0], ta0 + 3);
        CHECK_EQ(rc.rnd.ts[1], d0 + 3);
        CHECK_EQ(rc.rnd.chain.cur, 0u);
        CHECK_EQ(rc.rnd.chain.busy, 0u);
        for (unsigned t = 0; t < 3; t++) {
            const uint8_t *ta = (const uint8_t *)rc.rnd.b[AGX_RB_KQ_TA].va + ((ta0 + t) & 0xff) * AGX_KSM_ENTRY_BYTES;
            const uint8_t *p = t == 0 ? (const uint8_t *)rc.rnd.chain.s[0].b[2].va : (const uint8_t *)rc.rnd.chain.s[t].b[2].va;
            uint32_t w;

            CHECK_EQ(kq_w(ta, 0x10), rc.rnd.chain.s[t].b[0].fwva);
            memcpy(&w, p + AGX_RND_PM_S1 + 0xc, 4);
            CHECK_EQ(w, agx_rnd_chain_hwid(&rc.rnd, t));
        }
        CHECK_EQ(rc.rnd.chain.s[2].val_3d, 0x5a5a1000u + 2 * (j0 + 3) + 1);
    }
    {   /* SECS0: the RenderUserOff policy applies to the slots' buffers as it does to the instance's own (reconcile): the context-store buffer (CSW; RTM / PML / PMB are never switchable, SECDEF) of every slot leaves the user context, stays in context 0 */
        const struct agx_ksm_buf *rtm[4] = {&rc.rnd.b[AGX_RB_CSW], &rc.rnd.chain.s[1].b[6], &rc.rnd.chain.s[2].b[6], &rc.rnd.chain.s[3].b[6]};
        uint32_t old = 0;
        int n;

        for (unsigned s = 0; s < 4; s++)
            CHECK(agx_uat_any_mapped(rc.rnd.guat, rtm[s]->gpu, rtm[s]->bytes) && agx_uat_any_mapped(g.mm.uat, rtm[s]->gpu, rtm[s]->bytes));
        rc.rnd.user_off = 1u << AGX_RB_CSW;
        n = agx_rnd_reconcile(&g.dev, &g.mm, &rc.rnd, ctx, &old);
        CHECK(n >= 1);
        for (unsigned s = 0; s < 4; s++)
            CHECK(!agx_uat_any_mapped(rc.rnd.guat, rtm[s]->gpu, rtm[s]->bytes) && agx_uat_any_mapped(g.mm.uat, rtm[s]->gpu, rtm[s]->bytes));
        rc.rnd.user_off = 0; /* and back */
        n = agx_rnd_reconcile(&g.dev, &g.mm, &rc.rnd, ctx, &old);
        CHECK(n >= 1);
        for (unsigned s = 0; s < 4; s++)
            CHECK(agx_uat_any_mapped(rc.rnd.guat, rtm[s]->gpu, rtm[s]->bytes));
    }
    /* off: a fresh instance of the next context slot gets no extra slot */
    g.chain_passes = 0;
    {
        static struct agx_gpu_rctx rc2;

        CHECK_EQ(agx_gpu_rctx_create_policy(&g, &rc2, slot + 1, ctx + 1, NULL, 20, NULL, &cr, &(struct agx_gpu_render_policy){.heap_blocks = 16, .listed_blocks = 4, .grow = 1, .ta_pmflag = 1}), AGX_OK);
        CHECK_EQ(rc2.rnd.chain.n, 0u);
        CHECK_EQ(rc2.rnd.chain.want, 0u);
    }
    script = SCRIPT_NONE;
}

/* ---- RTMCAP (RE-ANSWER-NATIVEPERF-Q5Q9 1.3): ChainRtmCap and RtmZeroPass ---- */
TEST(rtmcap_helpers_cap_rounding_the_zero_decision_and_dirty) {
    CHECK_EQ(agx_rnd_slot_rtm_bytes(0x410000, 0), 0x410000u);           /* off */
    CHECK_EQ(agx_rnd_slot_rtm_bytes(0x410000, 512u << 10), 0x80000u);   /* 512 KiB */
    CHECK_EQ(agx_rnd_slot_rtm_bytes(0x410000, (512u << 10) + 1), 0x84000u); /* 16 KiB rounded up */
    CHECK_EQ(agx_rnd_slot_rtm_bytes(0x410000, 8u << 20), 0x410000u);    /* never above the instance's */
    {
        char a, b;

        CHECK(!agx_rnd_rtm_zero_skip(0, 0, 1, &a, 5, &a, 5));  /* knob at its default: always zero */
        CHECK(agx_rnd_rtm_zero_skip(1, 0, 1, &a, 5, &a, 5));
        CHECK(!agx_rnd_rtm_zero_skip(1, 1, 1, &a, 5, &a, 5));  /* KEEP_SCENE */
        CHECK(!agx_rnd_rtm_zero_skip(1, 0, 0, &a, 5, &a, 5));  /* no valid layout */
        CHECK(!agx_rnd_rtm_zero_skip(1, 0, 1, &b, 5, &a, 5));  /* another buffer / first use */
        CHECK(!agx_rnd_rtm_zero_skip(1, 0, 1, NULL, 5, NULL, 5));
        CHECK(!agx_rnd_rtm_zero_skip(1, 0, 1, &a, 5, &a, 6));  /* a different need */
    }
    {
        static struct agx_rnd r;
        char a;

        memset(&r, 0, sizeof r);
        r.rtm_pz_va = &a;
        r.rtm_pz_need = 7;
        for (unsigned s = 0; s < AGX_RND_CHAIN_SLOTS; s++) {
            r.chain.s[s].rtm_pz_va = &a;
            r.chain.s[s].rtm_pz_need = 7;
        }
        agx_rnd_rtm_dirty(&r);
        CHECK(r.rtm_pz_va == NULL && r.rtm_pz_need == 0);
        for (unsigned s = 0; s < AGX_RND_CHAIN_SLOTS; s++)
            CHECK(r.chain.s[s].rtm_pz_va == NULL);
        agx_rnd_rtm_dirty(NULL);
    }
}

TEST(rtmcap_rtm_zero_pass_0_skips_the_zeroing_of_a_same_need_pass_keeps_it_at_the_default_and_after_dirty) {
    struct agx_gpu_submit_res r;
    agx_submit_limits l = limits();
    uint8_t *rtm;

    for (unsigned off = 0; off < 2; off++) {
        proc_ctx();
        proc_vm(1);
        blob_build(1);
        g.dev.rtm_zero_pass_off = off != 0;
        agx_rnd_rtm_dirty(&g.rnd);
        g.rnd.rtm_pz_skips = 0;
        CHECK_EQ(agx_gpu_submit_render_proc(&g, NULL, &pvm, cache_cb, NULL, blob, blob_len, &l, 20, &r), AGX_OK);
        rtm = (uint8_t *)g.rnd.b[AGX_RB_RTM].va;
        CHECK(g.rnd.rtm_lay.need > 0x200);
        CHECK_EQ(g.rnd.rtm_pz_skips, 0u);               /* the first use of a buffer zeroes in both modes */
        CHECK(g.rnd.rtm_pz_va != NULL);                 /* what the buffer was zeroed for is recorded in both modes */
        rtm[0x100] = 0xa5;                              /* what the tiler left */
        CHECK_EQ(agx_gpu_submit_render_proc(&g, NULL, &pvm, cache_cb, NULL, blob, blob_len, &l, 20, &r), AGX_OK);
        if (off) {
            CHECK_EQ(g.rnd.rtm_pz_skips, 1u);
            CHECK_EQ(rtm[0x100], 0xa5);                 /* not zeroed again */
            agx_rnd_rtm_dirty(&g.rnd);                  /* a recovery / partial render / fault in between */
            CHECK_EQ(agx_gpu_submit_render_proc(&g, NULL, &pvm, cache_cb, NULL, blob, blob_len, &l, 20, &r), AGX_OK);
            CHECK_EQ(g.rnd.rtm_pz_skips, 1u);
            CHECK_EQ(rtm[0x100], 0);                    /* zeroed again */
        } else {
            CHECK_EQ(g.rnd.rtm_pz_skips, 0u);
            CHECK_EQ(rtm[0x100], 0);                    /* the default zeroes every pass, as before */
        }
    }
    g.dev.rtm_zero_pass_off = 0;
    script = SCRIPT_NONE;
}

/* RTMCAP review: agx_gpu_render_job itself forgets the zeroing of a job that did not end cleanly (every caller: submit_passes, the first-light / monitor render), a clean job keeps it */
TEST(rtmcap_render_job_forgets_the_rtm_zeroing_of_a_job_that_did_not_end_cleanly) {
    struct agx_gpu_submit_res r;
    struct agx_gpu_job_res jr;
    agx_submit_limits l = limits();

    proc_ctx();
    proc_vm(1);
    blob_build(1);
    g.dev.rtm_zero_pass_off = 1;
    agx_rnd_rtm_dirty(&g.rnd);
    CHECK_EQ(agx_gpu_submit_render_proc(&g, NULL, &pvm, cache_cb, NULL, blob, blob_len, &l, 20, &r), AGX_OK);
    CHECK(g.rnd.rtm_pz_va != NULL);
    memset(&jr, 0, sizeof jr);
    agx_gpu_render_job(&g, ++g.rnd.job_n, 20, NULL, &jr); /* a clean job: the record stays */
    CHECK(jr.done);
    CHECK(g.rnd.rtm_pz_va != NULL);
    inject_s2_54 = 1; /* S2+0x54 after the stamps: not a clean end */
    memset(&jr, 0, sizeof jr);
    agx_gpu_render_job(&g, ++g.rnd.job_n, 20, NULL, &jr);
    inject_s2_54 = 0;
    CHECK(jr.done);
    CHECK_EQ(jr.s2_54, 1u);
    CHECK(g.rnd.rtm_pz_va == NULL && g.rnd.rtm_pz_need == 0);
    g.dev.rtm_zero_pass_off = 0;
    script = SCRIPT_NONE;
}

TEST(rtmcap_chain_rtm_cap_gives_the_extra_slots_a_smaller_rtm_a_pass_over_the_cap_runs_the_blob_serially_and_a_fit_chains) {
    static struct agx_gpu_rctx rc;
    struct agx_gpu_rctx_res cr;
    const struct agx_gpu_render_policy drv = agx_gpu_render_policy_driver(), pol = agx_gpu_rctx_slot_policy(&drv, 7);
    const unsigned slot = 7, ctx = 8;
    struct agx_gpu_submit_res r;
    agx_submit_limits l = limits();
    uint64_t need;

    ensure_boot();
    script = SCRIPT_SUBMIT;
    g.chain_passes = 3;
    g.chain_rtm_cap_kib = 512;
    log_reset();
    CHECK_EQ(agx_gpu_rctx_create_policy(&g, &rc, slot, ctx, NULL, 20, NULL, &cr, &pol), AGX_OK);
    CHECK_EQ(rc.rnd.chain.n, 3u);
    CHECK_EQ(rc.rnd.chain.rtm_cap, (uint64_t)512u << 10);
    CHECK(rc.rnd.b[AGX_RB_RTM].bytes > (uint64_t)512u << 10);               /* slot 0 keeps the instance's own RTM */
    CHECK_EQ(rc.rnd.chain.s[1].b[4].bytes, (uint64_t)512u << 10);           /* the extra slots: capped */
    CHECK_EQ(rc.rnd.chain.s[2].b[4].bytes, (uint64_t)512u << 10);
    CHECK_EQ(rc.rnd.chain.s[1].b[0].bytes, rc.rnd.b[AGX_RB_TA].bytes);       /* nothing else changed */
    CHECK(strstr(logtext, "ChainRtmCap: extra-slot RTM capped") != NULL);
    /* a pass that fits: chained, as before */
    proc_vm(1);
    chain_blob(3, 1);
    g.chain_blobs = g.chain_passes_run = g.chain_aborts = g.chain_busy_refused = g.chain_rtm_serial = 0;
    g.partial_latched = 0;
    CHECK_EQ(agx_gpu_submit_render_proc(&g, &rc, &pvm, cache_cb, NULL, blob, blob_len, &l, 20, &r), AGX_OK);
    need = rc.rnd.rtm_lay.need;
    CHECK(need > 0 && need <= (uint64_t)512u << 10);
    CHECK_EQ(g.chain_blobs, 1u);
    CHECK_EQ(g.chain_rtm_serial, 0u);
    CHECK_EQ(r.passes_done, 3u);
    /* a cap below the need of its passes: the extra slots are smaller than the layout, the blob runs one pass at a time (slot 0), nothing is refused, nothing is kicked half way */
    {
        static struct agx_gpu_rctx rc2;
        const struct agx_gpu_render_policy pol2 = agx_gpu_rctx_slot_policy(&drv, 8);

        g.chain_rtm_cap_kib = 16; /* 16 KiB: below any real layout */
        g.chain_passes = 3;
        CHECK_EQ(agx_gpu_rctx_create_policy(&g, &rc2, 8, 9, NULL, 20, NULL, &cr, &pol2), AGX_OK);
        CHECK_EQ(rc2.rnd.chain.n, 3u);
        CHECK_EQ(rc2.rnd.chain.s[1].b[4].bytes, (uint64_t)16u << 10);
        proc_vm(1);
        chain_blob(3, 1);
        g.chain_blobs = g.chain_passes_run = g.chain_aborts = g.chain_busy_refused = g.chain_rtm_serial = 0;
        g.partial_latched = 0;
        log_reset();
        CHECK_EQ(agx_gpu_submit_render_proc(&g, &rc2, &pvm, cache_cb, NULL, blob, blob_len, &l, 20, &r), AGX_OK);
        CHECK_EQ(g.chain_blobs, 0u);                 /* not chained */
        CHECK_EQ(g.chain_rtm_serial, 1u);
        CHECK_EQ(g.chain_aborts, 0u);
        CHECK_EQ(r.passes_done, 3u);                 /* but all three passes ran, serially */
        CHECK(strstr(logtext, "needs 0x") != NULL && strstr(logtext, "ChainRtmCap") != NULL);
    }
    g.chain_rtm_cap_kib = 0;
    g.chain_passes = 0;
    script = SCRIPT_NONE;
}

/* ---- DWMCHAIN (ChainLate): an instance without chain slots (adopted at the attach, or made while ChainPasses was off) gets them when it is handed out again ---- */
TEST(dwmchain_slots_made_late_chain_a_blob_with_the_capped_rtm_and_a_refused_late_try_leaves_the_instance_serial) {
    static struct agx_gpu_rctx rc;
    struct agx_gpu_rctx_res cr;
    const struct agx_gpu_render_policy drv = agx_gpu_render_policy_driver(), pol = agx_gpu_rctx_slot_policy(&drv, 7);
    const unsigned slot = 7, ctx = 8;
    struct agx_gpu_submit_res r;
    agx_submit_limits l = limits();

    ensure_boot();
    script = SCRIPT_SUBMIT;
    g.chain_passes = 0;
    g.chain_late = 0;
    CHECK_EQ(agx_gpu_rctx_create_policy(&g, &rc, slot, ctx, NULL, 20, NULL, &cr, &pol), AGX_OK);
    CHECK_EQ(rc.rnd.chain.n, 0u);
    /* the late allocation on the live instance (the hand-out path is the first test's; destroy / reuse of a rctx under the scripted submit firmware does not run a submit in this harness) */
    g.chain_passes = 3;
    CHECK_EQ(agx_rnd_chain_late(&g.dev, &g.mm, &g.ksm, &rc.rnd, slot, 3, (uint64_t)AGX_RND_CHAIN_LATE_RTM_KIB << 10), AGX_OK);
    CHECK_EQ(rc.rnd.chain.n, 3u);
    CHECK_EQ(rc.rnd.chain.s[2].b[4].bytes, (uint64_t)AGX_RND_CHAIN_LATE_RTM_KIB << 10);
    CHECK_EQ(rc.rnd.chain.unbound, 1u);                /* made on a live queue: not usable until the firmware was told the IDs ... */
    proc_vm(1);
    chain_blob(3, 1);
    g.chain_blobs = 0;
    g.partial_latched = 0;
    CHECK_EQ(agx_gpu_submit_render_proc(&g, &rc, &pvm, cache_cb, NULL, blob, blob_len, &l, 20, &r), AGX_OK);
    CHECK_EQ(g.chain_blobs, 0u);                       /* ... so the blob ran serially */
    CHECK_EQ(r.passes_done, 3u);
    rc.rnd.chain.unbound = 0;                          /* (the hand-out does this with agx_gpu_render_chain_bind: the first test) */
    proc_vm(1);
    chain_blob(3, 1);
    g.chain_blobs = g.chain_passes_run = g.chain_aborts = g.chain_busy_refused = g.chain_rtm_serial = 0;
    g.partial_latched = 0;
    CHECK_EQ(agx_gpu_submit_render_proc(&g, &rc, &pvm, cache_cb, NULL, blob, blob_len, &l, 20, &r), AGX_OK);
    CHECK_EQ(g.chain_blobs, 1u);                      /* the blob chained on an instance that had no slots when it was made */
    CHECK_EQ(g.chain_passes_run, 3u);
    CHECK_EQ(g.chain_rtm_serial, 0u);
    CHECK_EQ(g.chain_aborts, 0u);
    CHECK_EQ(r.passes_done, 3u);
    /* a refusal: a slot count the instance's HW-buffer IDs cannot give (a context index past the last ID) is counted, logged once and leaves the instance serial */
    {
        static struct agx_gpu_rctx rr;
        struct agx_gpu_rctx *q = &rr;

        memset(&rr, 0, sizeof rr);
        rr.rnd.allocated = 1;
        agx_rnd_cfg_reset(&rr.rnd.cfg);
        log_reset();
        CHECK(agx_rnd_chain_late(&g.dev, &g.mm, &g.ksm, &q->rnd, 20, 3, (uint64_t)512u << 10) != AGX_OK); /* instance 20: no ID range left */
        CHECK(q->rnd.chain.late_tried);
        CHECK_EQ(q->rnd.chain.n, 0u);
        CHECK(strstr(logtext, "no HW-buffer IDs") != NULL);
        CHECK_EQ(agx_rnd_chain_late(&g.dev, &g.mm, &g.ksm, &q->rnd, 20, 3, 0), AGX_EAGAIN);              /* not tried again */
        CHECK_EQ(agx_rnd_chain_late(NULL, &g.mm, &g.ksm, &q->rnd, 0, 3, 0), AGX_EINVAL);
    }
    g.chain_late = 0;
    g.chain_passes = 0;
    g.chain_late_ok = g.chain_late_refused = 0;
    script = SCRIPT_NONE;
}

TEST(dwmchain_the_knob_is_wired_registry_startdevice_runtime_and_the_diag_line) {
    static char src[4u << 20];
    FILE *fp = fopen(AGX_CORE_DIR "/../wddm/agx_wddm.c", "rb");
    size_t n = fp ? fread(src, 1, sizeof src - 1, fp) : 0;

    if (fp)
        fclose(fp);
    src[n] = 0;
    CHECK(n > 0);
    CHECK(strstr(src, "a->g.chain_late = (uint32_t)a->prm.chain_late;") != NULL);
    CHECK(strstr(src, "t.chain_late = &a->g.chain_late;") != NULL);
    CHECK(strstr(src, "case AGX_KNOB_CHAIN_LATE: a->prm.chain_late = io->value; break;") != NULL);
    fp = fopen(AGX_CORE_DIR "/../wddm/agx_wddm_aux.c", "rb");
    n = fp ? fread(src, 1, sizeof src - 1, fp) : 0;
    if (fp)
        fclose(fp);
    src[n] = 0;
    CHECK(strstr(src, "{L\"ChainLate\", offsetof(struct agx_params, chain_late)}") != NULL);
    CHECK(strstr(src, "p->chain_late = 0; /* DWMCHAIN: off */") != NULL);
    CHECK(strstr(src, "p->chain_late = p->chain_late > 1 ? 0 : p->chain_late;") != NULL);
}

TEST(rtmcap_the_two_knobs_are_wired_registry_startdevice_runtime) {
    static char src[4u << 20];
    FILE *fp = fopen(AGX_CORE_DIR "/../wddm/agx_wddm.c", "rb");
    size_t n = fp ? fread(src, 1, sizeof src - 1, fp) : 0;

    if (fp)
        fclose(fp);
    src[n] = 0;
    CHECK(n > 0);
    CHECK(strstr(src, "a->g.chain_rtm_cap_kib = (uint32_t)a->prm.chain_rtm_cap;") != NULL);
    CHECK(strstr(src, "a->g.dev.rtm_zero_pass_off = a->prm.rtm_zero_pass == 0;") != NULL);
    CHECK(strstr(src, "t.chain_rtm_cap_kib = &a->g.chain_rtm_cap_kib;") != NULL);
    CHECK(strstr(src, "t.rtm_zero_pass_off = &a->g.dev.rtm_zero_pass_off;") != NULL);
    CHECK(strstr(src, "case AGX_KNOB_CHAIN_RTM_CAP: a->prm.chain_rtm_cap = io->value; break;") != NULL);
    CHECK(strstr(src, "case AGX_KNOB_RTM_ZERO_PASS: a->prm.rtm_zero_pass = io->value; break;") != NULL);
    fp = fopen(AGX_CORE_DIR "/../wddm/agx_wddm_aux.c", "rb");
    n = fp ? fread(src, 1, sizeof src - 1, fp) : 0;
    if (fp)
        fclose(fp);
    src[n] = 0;
    CHECK(strstr(src, "{L\"ChainRtmCap\", offsetof(struct agx_params, chain_rtm_cap)}") != NULL);
    CHECK(strstr(src, "{L\"RtmZeroPass\", offsetof(struct agx_params, rtm_zero_pass)}") != NULL);
    CHECK(strstr(src, "p->chain_rtm_cap = 0; /* RTMCAP: off */") != NULL);       /* defaults: cap off, zero every pass */
    CHECK(strstr(src, "p->rtm_zero_pass = 1; /* RTMCAP: zero every pass, as before */") != NULL);
}

/* the registry value, the StartDevice copy and the runtime knob of ChainPasses are wired (the Windows glue is checked by its text, as for the other knobs) */
TEST(chain_the_registry_value_the_startdevice_copy_and_the_runtime_knob_are_wired) {
    static char src[4u << 20];
    FILE *fp = fopen(AGX_CORE_DIR "/../wddm/agx_wddm.c", "rb");
    size_t n = fp ? fread(src, 1, sizeof src - 1, fp) : 0;

    if (fp)
        fclose(fp);
    src[n] = 0;
    CHECK(n > 0);
    CHECK(strstr(src, "a->g.chain_passes = (uint32_t)a->prm.chain_passes;") != NULL);
    CHECK(strstr(src, "t.chain_passes = &a->g.chain_passes;") != NULL);
    CHECK(strstr(src, "case AGX_KNOB_CHAIN_PASSES: a->prm.chain_passes = io->value; break;") != NULL);
    fp = fopen(AGX_CORE_DIR "/../wddm/agx_wddm_aux.c", "rb");
    n = fp ? fread(src, 1, sizeof src - 1, fp) : 0;
    if (fp)
        fclose(fp);
    src[n] = 0;
    CHECK(strstr(src, "{L\"ChainPasses\", offsetof(struct agx_params, chain_passes)}") != NULL);
    CHECK(strstr(src, "p->chain_passes = 0; /* CHAIN stage 1: off */") != NULL); /* default off */
    CHECK(strstr(src, "p->chain_passes = p->chain_passes > 8 ? 0 : p->chain_passes;") != NULL);
    CHECK_EQ(AGX_RND_CHAIN_SLOTS, 8u);
    CHECK_EQ(AGX_RND_CHAIN_SLOTS, AGX_SUBMIT_MAX_PASSES);
}
