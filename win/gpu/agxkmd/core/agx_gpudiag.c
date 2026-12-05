/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* Firmware-side hang diagnostics, the gathering half: see agx_gpudiag.h. Read only. The text half is agx_diag_fmt.c. */
#include "agx_gpudiag.h"
#include "agx_gpudiag_job.h"
#include "agx_crash.h"
#include "agx_regs.h"

/* ---- rings of the core ---- */
struct memring {
    const struct agx_fwring *r;
};

static int memring_fetch(void *ctx, uint32_t idx, uint8_t e[AGX_DIAG_ENTRY])
{
    const struct memring *m = ctx;
    const uint8_t *p = m->r->data + (size_t)idx * AGX_FWRING_ENTRY;
    unsigned i;

    for (i = 0; i < AGX_FWRING_ENTRY; i++)
        e[i] = p[i];
    return 1;
}

void agx_diag_ring_tail(struct agx_dsink *s, const char *who, const struct agx_fwring *r, unsigned n)
{
    struct memring m = {r};
    struct agx_diag_ringv v = {0};

    if (r != NULL && r->hdr != NULL && r->data != NULL && r->slots != 0) {
        v.slots = r->slots;
        v.rd = r->hdr[0];
        v.wr = r->hdr[8];
        v.consumed = r->consumed;
        v.proto_err = r->proto_err;
        v.stopped = r->stopped;
        v.fetch = memring_fetch;
        v.ctx = &m;
    }
    agx_diag_ring_view(s, who, &v, n);
}

static void dwords(struct agx_dsink *s, const uint32_t *d, unsigned n)
{
    unsigned j;

    for (j = 0; j < n; j++) {
        agx_dsink_ch(s, ' ');
        agx_dsink_hex(s, d[j], 8);
    }
}

void agx_diag_ring_stats(struct agx_dsink *s, const char *who, const struct agx_fwring_set *set)
{
    unsigned t;

    agx_diag_pre(s, who);
    agx_dsink_str(s, " stats:");
    agx_diag_kd(s, "faults", set->faults);
    agx_diag_kd(s, "chan_errors", set->chan_errors);
    agx_diag_kd(s, "other", set->other);
    agx_diag_kd(s, "memreqs", set->memreqs);
    agx_diag_kd(s, "replies_owed", set->replies_owed);
    agx_diag_kd(s, "restart_latched", set->restart_latched);
    agx_diag_kd(s, "dropped_after_restart", set->dropped_after_restart);
    agx_diag_nl(s);
    agx_diag_pre(s, who);
    agx_dsink_str(s, " types:");
    for (t = 0; t < 64; t++)
        if (set->ev_type_n[t] != 0) {
            agx_dsink_ch(s, ' ');
            agx_dsink_dec(s, t);
            agx_dsink_ch(s, 'x');
            agx_dsink_dec(s, set->ev_type_n[t]);
        }
    agx_diag_nl(s);
    if (set->faults != 0) {
        agx_diag_pre(s, who);
        agx_dsink_str(s, " last type-4:");
        dwords(s, set->last_fault, AGX_FWRING_DWORDS);
        agx_diag_nl(s);
        agx_diag_pre(s, who);
        agx_dsink_str(s, " last restart: fw_qword");
        agx_dsink_hex(s, set->last_restart.fw_qword, 16);
        agx_diag_kv(s, "stamp_idx", set->last_restart.stamp_idx, 8);
        agx_diag_nl(s);
    }
    if (set->chan_errors != 0) {
        agx_diag_pre(s, who);
        agx_dsink_str(s, " last type-7:");
        agx_diag_kd(s, "kind", set->last_chan_err.kind);
        agx_diag_kd(s, "arg2", set->last_chan_err.arg2);
        agx_diag_kv(s, "stamp_idx", set->last_chan_err.stamp_idx, 8);
        agx_diag_kv(s, "stamp_val", set->last_chan_err.stamp_val, 8);
        agx_diag_nl(s);
    }
}

/* ---- queues ---- */
static const uint8_t *bufp(const struct agx_rnd *r, unsigned b, size_t off, size_t need)
{
    if (r->b[b].va == NULL || r->b[b].bytes < off + need)
        return NULL;
    return (const uint8_t *)r->b[b].va + off;
}

static void words_line(struct agx_dsink *s, const char *label, const char *what, const uint8_t *p, size_t off, unsigned n)
{
    unsigned j;

    agx_diag_pre(s, "queue ");
    agx_dsink_str(s, label);
    agx_dsink_ch(s, ' ');
    agx_dsink_str(s, what);
    agx_dsink_str(s, " +");
    agx_dsink_hex(s, off, 0);
    agx_dsink_ch(s, ':');
    if (p == NULL) {
        agx_dsink_str(s, " (buffer not allocated)\n");
        return;
    }
    for (j = 0; j < n; j++) {
        agx_dsink_ch(s, ' ');
        agx_dsink_hex(s, agx_crash_word(p, off + 4u * n, off + 4u * j), 8);
    }
    agx_diag_nl(s);
}

void agx_diag_queue(struct agx_dsink *s, const char *label, const struct agx_rnd *r)
{
    static const unsigned ch[2] = {AGX_RB_CH_TA, AGX_RB_CH_3D};
    unsigned c;
    const uint8_t *p;

    agx_diag_pre(s, "queue ");
    agx_dsink_str(s, label);
    agx_dsink_str(s, ":");
    agx_diag_kd(s, "allocated", r->allocated);
    agx_diag_kd(s, "queues", r->queues);
    agx_diag_kd(s, "hw_ta", r->hw[0]);
    agx_diag_kd(s, "hw_3d", r->hw[1]);
    agx_diag_kd(s, "job_n", r->job_n);
    agx_diag_kd(s, "count_ta", (uint32_t)r->count[0]);
    agx_diag_kd(s, "count_3d", (uint32_t)r->count[1]);
    agx_diag_kv(s, "ts_ta", r->ts[0], 0);
    agx_diag_kv(s, "ts_3d", r->ts[1], 0);
    agx_diag_kv(s, "val_ta", r->val_ta, 8);
    agx_diag_kv(s, "val_3d", r->val_3d, 8);
    agx_diag_kv(s, "last_ta_ts", r->last_ta_ts, 0);
    agx_diag_kv(s, "last_3d_ts", r->last_3d_ts, 0);
    agx_diag_kd(s, "grow_fallback", r->grow_fallback);
    agx_diag_nl(s);
    if (!r->allocated)
        return;
    for (c = 0; c < 2; c++) { /* channel state P (+0) and header H (+0x80) of the REC page layout: 8 dwords each, the part the firmware updates first */
        p = bufp(r, ch[c], 0, 0xa0);
        words_line(s, label, c == 0 ? "TA chan P" : "3D chan P", p, 0, 8);
        words_line(s, label, c == 0 ? "TA chan H" : "3D chan H", p, 0x80, 8);
    }
    for (c = 0; c < 2; c++) { /* FWREC.md: the kick entries around the last kick of each queue (word0: bits 1:0 = 2 skip, the firmware's recovery walk sets bit 1; +0x10 the
                               * command pointer the walk reads, 0 = never written) */
        const unsigned kb = c == 0 ? AGX_RB_KQ_TA : AGX_RB_KQ_3D;
        const uint64_t last = c == 0 ? r->last_ta_ts : r->last_3d_ts;

        agx_diag_pre(s, "queue ");
        agx_dsink_str(s, label);
        agx_dsink_str(s, c == 0 ? " TA kick" : " 3D kick");
        for (uint64_t t = last == 0 ? 0 : last - 1; t <= last + 1; t++) {
            const uint8_t *e = bufp(r, kb, (size_t)(t & 0xff) * AGX_KSM_ENTRY_BYTES, 0x18);

            agx_diag_kv(s, "ts", t, 0);
            if (e == NULL) {
                agx_dsink_str(s, " (buffer not allocated)");
                break;
            }
            agx_diag_kv(s, "w0", (uint64_t)agx_crash_word(e, 0x18, 0) | (uint64_t)agx_crash_word(e, 0x18, 4) << 32, 16);
            agx_diag_kv(s, "cmd", (uint64_t)agx_crash_word(e, 0x18, 0x10) | (uint64_t)agx_crash_word(e, 0x18, 0x14) << 32, 16);
        }
        agx_diag_nl(s);
    }
    p = bufp(r, AGX_RB_TA, 0, AGX_RND_TA_THR + 0x10);
    words_line(s, label, "TA thr/tsq", p, AGX_RND_TA_THR, 4);
    p = bufp(r, AGX_RB_3D, 0, AGX_RND_3D_THR + 0x10);
    words_line(s, label, "3D thr/tsq", p, AGX_RND_3D_THR, 4);
    p = bufp(r, AGX_RB_PMS, 0, AGX_RND_PM_S2 + 0x58);
    agx_diag_pre(s, "queue ");
    agx_dsink_str(s, label);
    agx_dsink_str(s, " PM:");
    if (p == NULL) {
        agx_dsink_str(s, " (buffer not allocated)\n");
    } else {
        /* FWREC2.md Q1: S1+0x00 = 3D consumption (F:0xbfd8 += 3D rec +0x2209), +0x04 = 3D passes, +0x14 = TA passes, +0x1c = the PB reset the recovery left pending (F:0xf99c);
         * after a recovery phase 2 resumes the PB's paused TA queues only when +0x14 == +0x00 */
        agx_diag_kv(s, "S1+0x00", agx_crash_word(p, AGX_RND_PM_S2 + 0x58, AGX_RND_PM_S1 + 0x00), 8);
        agx_diag_kv(s, "S1+0x04", agx_crash_word(p, AGX_RND_PM_S2 + 0x58, AGX_RND_PM_S1 + 0x04), 8);
        agx_diag_kv(s, "S1+0x14", agx_crash_word(p, AGX_RND_PM_S2 + 0x58, AGX_RND_PM_S1 + 0x14), 8);
        agx_diag_kv(s, "S1+0x1c", agx_crash_word(p, AGX_RND_PM_S2 + 0x58, AGX_RND_PM_S1 + 0x1c), 8);
        agx_diag_kv(s, "S1+0x70", agx_crash_word(p, AGX_RND_PM_S2 + 0x58, AGX_RND_PM_S1 + 0x70), 8);
        agx_diag_kv(s, "S2+0x54", agx_crash_word(p, AGX_RND_PM_S2 + 0x58, AGX_RND_PM_S2 + 0x54), 8);
        agx_diag_nl(s);
    }
}

/* ---- the report ---- */
static void inval_rnd(agx_os *os, const struct agx_rnd *r)
{
    /* the firmware writes these words: drop the CPU's copy before the read (the same ranges the render job reads) */
    if (!r->allocated)
        return;
    if (r->b[AGX_RB_CH_TA].va != NULL && r->b[AGX_RB_CH_TA].bytes >= 0xa0)
        agx_dcache_inval(os, r->b[AGX_RB_CH_TA].va, 0xa0);
    if (r->b[AGX_RB_CH_3D].va != NULL && r->b[AGX_RB_CH_3D].bytes >= 0xa0)
        agx_dcache_inval(os, r->b[AGX_RB_CH_3D].va, 0xa0);
    if (r->b[AGX_RB_TA].va != NULL && r->b[AGX_RB_TA].bytes >= AGX_RND_TA_THR + 0x40)
        agx_dcache_inval(os, (const uint8_t *)r->b[AGX_RB_TA].va + AGX_RND_TA_THR, 0x40);
    if (r->b[AGX_RB_3D].va != NULL && r->b[AGX_RB_3D].bytes >= AGX_RND_3D_THR + 0x40)
        agx_dcache_inval(os, (const uint8_t *)r->b[AGX_RB_3D].va + AGX_RND_3D_THR, 0x40);
    if (r->b[AGX_RB_PMS].va != NULL && r->b[AGX_RB_PMS].bytes >= AGX_RND_PM_S2 + 0x60)
        agx_dcache_inval(os, r->b[AGX_RB_PMS].va, AGX_RND_PM_S2 + 0x60);
}

static void ring_set(struct agx_dsink *s, agx_os *os, const char *who, const struct agx_fwring_set *set, unsigned n)
{
    const struct agx_fwring *r = &set->ring[AGX_FWR_EVENT];

    if (!set->bound) {
        agx_diag_pre(s, who);
        agx_dsink_str(s, " ring: not bound (role not booted)\n");
        return;
    }
    if (r->hdr != NULL && r->data != NULL && r->slots != 0) {
        agx_dcache_inval(os, (const void *)r->hdr, 0x30);
        agx_dcache_inval(os, r->data, (size_t)r->slots * AGX_FWRING_ENTRY);
    }
    agx_diag_ring_tail(s, who, r, n);
    agx_diag_ring_stats(s, who, set);
}

static void crash_of(struct agx_dsink *s, agx_os *os, const char *who, const struct agx_rtkit_offer *o)
{
    const uint8_t *p;
    size_t n = AGX_CRASH_BYTES;

    if (!o->seen) {
        agx_diag_crash(s, who, 0, NULL, 0);
        return;
    }
    p = agx_map_phys(os, o->addr, n);
    if (p == NULL) {
        agx_diag_crash(s, who, o->addr, NULL, 0);
        return;
    }
    if (agx_crash_word(p, n, 0) != AGX_CRASH_CLHE)
        n = 0x40; /* nothing to decode: the first words say what the buffer holds (its fill) */
    agx_diag_crash(s, who, o->addr, p, n);
    agx_unmap_phys(os, (void *)p, AGX_CRASH_BYTES);
}

static uint32_t agx_diag_cookie(const void *cfg)
{
    const volatile uint8_t *c = (const volatile uint8_t *)cfg + AGX_FWCFG_PWR_COOKIE;

    return (uint32_t)c[0] | (uint32_t)c[1] << 8 | (uint32_t)c[2] << 16 | (uint32_t)c[3] << 24;
}

static void regs_of(struct agx_dsink *s, struct agx_gpu *g)
{
    agx_os *os = g->dev.os;

    agx_diag_pre(s, "state:");
    agx_diag_kd(s, "ready", g->ready);
    agx_diag_kd(s, "rings", g->rings);
    agx_diag_kd(s, "ksm_on", g->ksm_on);
    agx_diag_kd(s, "dm_done", g->dm_done);
    agx_diag_kd(s, "latched", g->partial_latched);
    agx_diag_kd(s, "latch_hung", g->latch_hung);
    agx_diag_kd(s, "latch_fault", g->latch_fault);
    agx_diag_kd(s, "latch_pm", g->latch_pm);
    agx_diag_kd(s, "partial_rec_n", g->partial_rec_n);
    agx_diag_kd(s, "sapt_fatal", g->dev.sapt_fatal);
    agx_diag_kd(s, "compl_mode", g->compl_mode);
    agx_diag_kd(s, "nops", g->nops);
    agx_diag_nl(s);
    if (g->fw.res[AGX_FWRES_T2].va != NULL) {
        agx_diag_pre(s, "recovery handshake (e730):");
        agx_diag_kv(s, "count", agx_gpu_rec_cnt(g), 0);
        agx_diag_kv(s, "state", agx_gpu_rec_u32(g, AGX_GPU_REC_ST), 0);
        agx_diag_kv(s, "host", agx_gpu_rec_u32(g, AGX_GPU_REC_HOST), 0);
        agx_diag_kv(s, "prog", agx_gpu_rec_u32(g, AGX_GPU_REC_PROG), 0);
        agx_diag_kv(s, "rec_n_at_start", g->rec_n, 0);
        agx_diag_nl(s);
        if (g->chain_blobs != 0 || g->chain_aborts != 0 || g->chain_busy_refused != 0 || g->chain_rtm_serial != 0 || g->chain_late_ok != 0 || g->chain_late_refused != 0) { /* CHAIN stage 1: a policy gap shows as chain_aborts */
            agx_diag_pre(s, "chained blobs");
            agx_diag_kv(s, "blobs", g->chain_blobs, 0);
            agx_diag_kv(s, "passes", g->chain_passes_run, 0);
            agx_diag_kv(s, "chain_aborts", g->chain_aborts, 0);
            agx_diag_kv(s, "busy_refused", g->chain_busy_refused, 0);
            if (g->chain_rtm_serial != 0) /* RTMCAP (ChainRtmCap): blobs that ran serially because a pass did not fit its capped slot RTM; absent while 0 (the line is as before) */
                agx_diag_kv(s, "rtm_serial", g->chain_rtm_serial, 0);
            if (g->chain_late_ok != 0 || g->chain_late_refused != 0) /* DWMCHAIN (ChainLate): instances that got their slots when handed out again / refused; absent while both 0 */
                agx_diag_kv(s, "late", g->chain_late_ok, 0), agx_diag_kv(s, "late_refused", g->chain_late_refused, 0);
            agx_diag_nl(s);
        }
        if (agx_gpu_rec_u32(g, AGX_GPU_REC_ST) == 1 && g->rec_pool == NULL) { /* KMDLATCH K3: the firmware parked itself after a type-4 and no recovery is acking it (REC_ST 1 is the whole boot's state until one runs); LATCHGUARD refuses on this line */
            agx_diag_pre(s, "fw self-stopped (REC_ST 1) without host ack");
            agx_diag_kv(s, "latched", g->partial_latched, 0);
            agx_diag_kv(s, "k1", g->selfstop_k1, 0);
            agx_diag_kv(s, "k2", g->selfstop_k2, 0);
            agx_diag_nl(s);
        }
        { /* ICACHE.md: the type-4 GPURestart packet the kext's drain case 4 copies (agx_fwring.h AGX_E730_RCV_*): kind -> restart class, the fault-select source the kext
           * writes to the MMU fault select before it reads the fault record (agx_mmu_fault_read; not written here: this report only reads) */
            const uint64_t sel = (uint64_t)agx_gpu_rec_u32(g, AGX_E730_RCV_SELECT) | (uint64_t)agx_gpu_rec_u32(g, AGX_E730_RCV_SELECT + 4) << 32;
            const uint32_t kind = agx_gpu_rec_u32(g, AGX_E730_RCV_KIND);

            agx_diag_pre(s, "recovery packet (e730+0x4a9c):");
            agx_diag_kv(s, "flag", agx_gpu_rec_u32(g, AGX_E730_RCV_FLAG), 0);
            agx_diag_kv(s, "a8", agx_gpu_rec_u32(g, AGX_E730_RCV_A8), 0);
            agx_diag_kv(s, "kind", kind, 0);
            agx_diag_kv(s, "select_src", sel, 0);
            agx_diag_kv(s, "select", agx_fwr_fault_select(sel), 0);
            agx_diag_kv(s, "b8", (uint64_t)agx_gpu_rec_u32(g, AGX_E730_RCV_B8) | (uint64_t)agx_gpu_rec_u32(g, AGX_E730_RCV_B8 + 4) << 32, 0);
            agx_diag_nl(s);
        }
        { /* FWREC.md: the last submitted HW timestamp table (table 1 entry 6) that a host-requested recovery walks to; valid entries only, at most 8 */
            unsigned shown = 0;

            const _Bool have = agx_ksm_lsub_get(&g->dev, 0, NULL, NULL) != 0;

            agx_diag_pre(s, "last submitted TS (state+0x274):");
            for (uint32_t q = 0; have && q < AGX_FWINIT_LSUB_QUEUES && shown < 8; q++) {
                uint32_t v = 0;
                uint64_t ts = 0;

                (void)agx_ksm_lsub_get(&g->dev, q, &v, &ts);
                if (v == 0 && ts == 0)
                    continue;
                agx_diag_kd(s, "q", q);
                agx_diag_kv(s, "valid", v, 0);
                agx_diag_kv(s, "ts", ts, 0);
                shown++;
            }
            if (!have)
                agx_dsink_str(s, " no table");
            else if (shown == 0)
                agx_dsink_str(s, " none");
            agx_diag_nl(s);
        }
        { /* FWREC.md: the recovery info list the walk fills (F:0xf99c: e730+0x4298 + 8 * n, n = e730+0x4a98; word0 bit 0 valid, bit 3 TA, bits 10:4 stamp index, word1 the
           * stamp value; the kext reads it in processFirmwareTACommandsRecovery kext); at most 8 entries */
            const uint32_t n = agx_gpu_rec_u32(g, AGX_E730_RINFO_N);

            agx_diag_pre(s, "recovery info (e730+0x4298):");
            agx_diag_kd(s, "n", n);
            for (uint32_t i = 0; i < n && i < 8 && AGX_E730_RINFO + 8u * i + 8u <= AGX_E730_RINFO_N; i++) {
                agx_diag_kv(s, "w0", agx_gpu_rec_u32(g, AGX_E730_RINFO + 8u * i), 8);
                agx_diag_kv(s, "w1", agx_gpu_rec_u32(g, AGX_E730_RINFO + 8u * i + 4u), 8);
            }
            agx_diag_nl(s);
        }
        agx_diag_pre(s, "power cookie:");
        agx_diag_kv(s, "cfg_1c99", g->fw.res[AGX_FWRES_CFG].va != NULL ? agx_diag_cookie(g->fw.res[AGX_FWRES_CFG].va) : 0, 0);
        agx_diag_kv(s, "e730_e718", agx_gpu_rec_u32(g, AGX_E730_PWR_E718), 0);
        agx_diag_kv(s, "bumps", g->pwr_cookie_bumps, 0);
        agx_diag_kv(s, "icache_done", g->icache_inv_done, 0);
        agx_diag_kv(s, "icache_timeout", g->icache_inv_timeout, 0);
        agx_diag_nl(s);
    }
    if (!agx_gpu_regs_ok(g)) {
        agx_diag_pre(s, "regs: GPU reported off (power block word PB+0x38 == 0) or the power block is not mapped: the ASC and GFX windows were NOT read\n");
        return;
    }
    agx_diag_pre(s, "asc:");
    agx_diag_kv(s, "cpu_control", agx_rd32(os, g->dev.asc_base + AGX_ASC_CPU_CONTROL), 8);
    agx_diag_kv(s, "cpu_status", agx_rd32(os, g->dev.asc_base + AGX_ASC_CPU_STATUS), 8);
    agx_diag_kv(s, "idle_status", agx_rd32(os, g->dev.asc_base + AGX_ASC_IDLE_STATUS), 8);
    agx_diag_nl(s);
    agx_diag_pre(s, "mmu fault (read only, no select written):");
    agx_diag_kv(s, "status", agx_rd64(os, g->dev.gfx_base + AGX_GFX_OFF_MMU_FAULT_STAT), 16);
    agx_diag_kv(s, "addr_word", agx_rd64(os, g->dev.gfx_base + AGX_GFX_OFF_MMU_FAULT_ADDR), 16);
    agx_diag_nl(s);
}

/* the physical addresses of what the report read, as the arguments of the EL2 monitor's `hwprobe gpu` (which reads the same memory when Windows no longer answers) */
static void addrs_of(struct agx_dsink *s, struct agx_gpu *g)
{
    const agx_fwinit_buf *t2 = &g->fw.res[AGX_FWRES_T2];

    agx_diag_pre(s, "monitor: hwprobe gpu");
    if (g->rtkit.crashlog_offer.seen) {
        agx_dsink_str(s, " crash ");
        agx_dsink_hex(s, g->rtkit.crashlog_offer.addr, 0);
    }
    if (t2->va != NULL && t2->pa != 0 && g->fwr.ring[AGX_FWR_EVENT].slots != 0) {
        agx_dsink_str(s, " ring ");
        agx_dsink_hex(s, t2->pa + g->fw.t2_off[16], 0);
        agx_dsink_ch(s, ' ');
        agx_dsink_hex(s, t2->pa + g->fw.t2_off[20], 0);
        agx_dsink_ch(s, ' ');
        agx_dsink_dec(s, g->fwr.ring[AGX_FWR_EVENT].slots);
    }
    if (t2->va != NULL && t2->pa != 0) {
        agx_dsink_str(s, " rec ");
        agx_dsink_hex(s, t2->pa + g->fw.t2_off[AGX_FWINIT_T2_E730], 0);
    }
    agx_diag_nl(s);
}

size_t agx_gpudiag_report(struct agx_gpu *g, const struct agx_gpu_rctx_pool *pool, const struct agx_diag_opts *o, char *buf, size_t cap)
{
    struct agx_dsink sk, *s = &sk;
    const unsigned n = (o != NULL && o->ring_n != 0) ? o->ring_n : AGX_DIAG_RING_N;
    unsigned i, shown = 0;

    agx_dsink_init(s, buf, cap);
    agx_diag_pre(s, "begin: reason ");
    agx_dsink_str(s, o != NULL && o->reason != NULL ? o->reason : "unspecified");
    if (o != NULL) {
        agx_diag_kd(s, "fence", o->fence);
        agx_dsink_str(s, " hung_slot ");
        if (o->hung_slot < 0)
            agx_dsink_str(s, "unknown");
        else
            agx_dsink_dec(s, (uint64_t)o->hung_slot);
    }
    agx_diag_nl(s);
    if (g == NULL || g->dev.os == NULL) {
        agx_diag_pre(s, "end: no device\n");
        return s->len;
    }
    regs_of(s, g);
    addrs_of(s, g);
    crash_of(s, g->dev.os, "fw0", &g->rtkit.crashlog_offer);
    if (g->bu.fw1 != NULL && g->fw1.stage)
        crash_of(s, g->dev.os, "fw1", &g->fw1.rtkit.crashlog_offer);
    ring_set(s, g->dev.os, "ev0", &g->fwr, n);
    ring_set(s, g->dev.os, "ev1", &g->fwr1, n);
    if (g->rnd.allocated) {
        inval_rnd(g->dev.os, &g->rnd);
        agx_diag_queue(s, "g->rnd", &g->rnd);
    }
    if (pool != NULL) {
        unsigned order[AGX_GPU_RCTX_SLOTS], k = 0;

        if (o != NULL && o->hung_slot >= 0 && (unsigned)o->hung_slot < AGX_GPU_RCTX_SLOTS)
            order[k++] = (unsigned)o->hung_slot;
        for (i = 0; i < AGX_GPU_RCTX_SLOTS; i++)
            if (o == NULL || o->hung_slot < 0 || (unsigned)o->hung_slot != i)
                order[k++] = i;
        for (i = 0; i < k && shown < AGX_DIAG_SLOTS; i++) {
            unsigned sl = order[i];
            const struct agx_gpu_rctx *rc = &pool->rc[sl];
            char lab[32];
            struct agx_dsink ls;

            /* STALL.md: a PARKED slot too (its queues stay registered with the firmware across a restart-device; their pointers are what the next instance resumes on) */
            if (pool->state[sl] != AGX_RSLOT_LIVE && pool->state[sl] != AGX_RSLOT_PARKED && !(o != NULL && o->hung_slot >= 0 && (unsigned)o->hung_slot == sl))
                continue;
            agx_dsink_init(&ls, lab, sizeof lab);
            agx_dsink_str(&ls, pool->state[sl] == AGX_RSLOT_PARKED ? "parked " : "slot ");
            agx_dsink_dec(&ls, sl);
            agx_dsink_str(&ls, " ctx ");
            agx_dsink_dec(&ls, rc->ctx);
            inval_rnd(g->dev.os, &rc->rnd);
            agx_diag_queue(s, lab, &rc->rnd);
            shown++;
        }
    }
    agx_diag_hung_job(s, g); /* DWMHANG.md Q4 (agx_gpudiag_job.c) */
    if (s->trunc) {
        /* make room for the marker: overwrite the tail */
        size_t keep = s->len > 40 ? s->len - 40 : 0;

        s->len = keep;
        s->p[keep] = 0;
        s->trunc = 0;
        agx_dsink_str(s, "\nGPUDIAG end: TRUNCATED (report buffer full)\n");
    } else {
        agx_dsink_str(s, "GPUDIAG end\n");
    }
    return s->len;
}
