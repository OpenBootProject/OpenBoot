/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The EL2 side of the vANS mediator: see el2_nvme_med.h (lock order, exit paths). Nothing here that runs after the launch prints, allocates or
 * starts the controller (tests/dbg_host/check_nvme_quiet.sh); prepare and system_off run before the guest or at its reset and may print. */

#include "el2_nvme_med.h"
#include "el2_nvme_reh.h"
#include "arm_cpu_regs.h"
#include "cpu_regs.h"
#include "el2_guest_cfg.h" /* el2_resume_elr */
#include "el2_mmio.h"
#include "lifeline.h"
#include "malloc.h"
#include "memory.h"
#include "nvme.h"
#include "nvme_med_guard.h"
#include "nvme_med_wlog.h"
#include "nvme_s1.h"
#include "nvme_window_cfg.h"
#include "obslot_boot_hw.h"
#include "smp.h"
#include "med_ram.h"
#include "string.h"
#include "utils.h"
#include "vans_regs.h"

#define MED_SHADOW_BYTES (VANS_HW_TAGS * 4096u) /* one page per hardware tag slot */

static struct nvme_med g_med;
static struct med_ram_store g_ram; /* the mediator keeps the pointer to the guest RAM ranges (nvme_med_init copies the cfg, not what it points to) */
static u32 g_lock;     /* med_lock */
static bool g_on;      /* the window is served; written before the launch */
static bool g_dead;    /* prepare failed: the window answers with CFS=1 and no hardware is used */
static bool g_shut;    /* nvme_shutdown ran: no hardware call after it; under g_lock */
static bool g_crashed; /* the RTKit crashed or a shutdown ran: no tag will complete, nothing spins for one */
static bool g_busy;    /* nvme_med_busy as of the last locked call: the lock-free hint of the exit tail */
static u64 g_serr_grace_end; /* CNTPCT_EL0 until which a further SError counts as the same incident as the first absorbed one; under g_lock */
static bool g_hw_off;  /* a guest SError followed a hardware access of ours: no hardware call from here on; under g_lock */
static u64 g_ticks_per_us;
static bool g_window_ok;           /* med_window_check at the last prepare accepted the GPT (a no-write build's "ok (not enabled)" counts) */
static char g_window_reason[24] = "not prepared";
#ifndef NVME_NO_WRITE
static char g_wdis_why[24]; /* the window check's reason when it refused, for `monitor nvme` */
#else
#define g_wdis_why ""
#endif
#if !defined(NVME_NO_WRITE) || defined(NVME_REHEARSAL)
static struct wlog_map g_wmap; /* refused (rehearsal: taken) writes are classified with the GPT S1 read and the window of this boot */
static struct wlog_agg g_wagg;
#endif
#ifndef NVME_NO_WRITE
#ifdef NVME_GPT_VALIDATE
static struct med_gpt g_gpt;
static u8 g_gpt_buf[6 * 4096] __attribute__((aligned(4096))); /* a GPT write is gathered here and a commit step runs from and to it: never a guest DMA target (resv) */
#endif
#endif
/* Breadcrumb of the real ANS access this core made in its current exit (0 = none): CRUMB(what, detail). Set by the hardware callbacks and the tick drain
 * only, immediately before the access, never by a guest window trap that stays inside the mediator. An SError taken at the next guest entry is absorbed only
 * when it is set. Cleared at every non-SError exit start and by the SError handler. */
#define CRUMB_SUBMIT 1u /* nvme_hw_submit: SQ entry, TCB, LINEAR_IOSQ_DB (detail: hardware tag) */
#define CRUMB_REAP   2u /* nvme_hw_reap: TCB_INVAL, TCB_STAT, CQ head and doorbell */
#define CRUMB_DRAIN  3u /* nvme_hw_rtkit_drain: the real ANS mailbox */
#define CRUMB(what, detail) (((what) << 16) | ((detail) & 0xffffu))
static u32 g_crumb[MAX_CPUS];
static struct nvme_serr_rec g_serr_rec; /* the first absorbed SError: what was in flight and how long ago (nvme_serr.h), published in the snapshot */
static u32 g_hw_real_crumb; /* the last callback that really touched the hardware (a reap that found no CQE and a refused submit do not) */
static u32 g_hw_last_crumb, g_hw_last_cpu; /* the last real ANS access of any core (under g_lock), for the FATAL dump */
static u64 g_hw_last_us;
static const struct nvme_med_hw *g_hw_real;
/* the last trapped access, for the FATAL dump (written under g_lock, read without it) */
static u32 g_last_off, g_last_size, g_last_cpu;
static u64 g_last_val, g_last_us;
static bool g_last_wr;

static bool med_trylock(void)
{
    u32 expected = 0;

    return __atomic_compare_exchange_n(&g_lock, &expected, 1, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED);
}

static void med_lock(void)
{
    while (!med_trylock())
        asm volatile("yield" ::: "memory");
}

static void med_unlock(void)
{
    __atomic_store_n(&g_busy, nvme_med_busy(&g_med) && !g_crashed && !nvme_med_is_dead(&g_med) && !g_shut, __ATOMIC_RELAXED); /* orphans of a dead ANS or a failed disk must not hold the vCPUs in a spin */
    __atomic_store_n(&g_lock, 0, __ATOMIC_RELEASE);
}

static u64 med_now_us(void)
{
    return mrs(CNTPCT_EL0) / g_ticks_per_us;
}

/* Every call is under g_lock. The crumb is written before the access: the SError is taken later, at the guest entry. */
static void med_crumb(u32 crumb)
{
    u32 cpu = (u32)smp_id();

    if (cpu < MAX_CPUS)
        __atomic_store_n(&g_crumb[cpu], crumb, __ATOMIC_RELAXED);
    g_hw_last_crumb = crumb, g_hw_last_cpu = cpu, g_hw_last_us = med_now_us();
}

static bool med_hw_submit(void *ctx, u32 hwtag, const struct nvme_sqe *sqe, u32 bytes, bool to_device)
{
    bool sent;

    med_crumb(CRUMB(CRUMB_SUBMIT, hwtag));
    sent = g_hw_real->submit(ctx, hwtag, sqe, bytes, to_device);
    if (sent)
        g_hw_real_crumb = CRUMB(CRUMB_SUBMIT, hwtag);
    return sent;
}

#ifdef NVME_MED_FAULT
/* Test image only: `monitor nvme drop N [ms]` (src/dbg/dbg_mon.c) writes N and ms into the snapshot. The next N real completions are consumed from the real CQ (head and
 * doorbell move, the controller is fine) and hidden from the mediator: forever with ms 0 (a lost completion), else given back ms milliseconds later (a late one). Not compiled
 * into any other image. */
#define FAULT_HOLD 4
static struct {
    struct nvme_cqe c;
    u64 due_us;
    bool used;
} g_fault_hold[FAULT_HOLD];

static bool med_fault_due(struct nvme_cqe *cqe)
{
    for (u32 i = 0; i < FAULT_HOLD; i++) {
        if (g_fault_hold[i].used && med_now_us() >= g_fault_hold[i].due_us) {
            *cqe = g_fault_hold[i].c;
            g_fault_hold[i].used = false;
            return true;
        }
    }
    return false;
}

static bool med_fault_hide(const struct nvme_cqe *cqe)
{
    struct nvme_med_snap *p = nvme_s1_med_snap();
    u32 n = __atomic_load_n(&p->fault_drop, __ATOMIC_RELAXED);

    while (n && !__atomic_compare_exchange_n(&p->fault_drop, &n, n - 1, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED))
        ;
    if (!n)
        return false;
    p->fault_dropped++;
    for (u32 i = 0; p->fault_ms && i < FAULT_HOLD; i++) {
        if (!g_fault_hold[i].used) {
            g_fault_hold[i].c = *cqe;
            g_fault_hold[i].due_us = med_now_us() + (u64)p->fault_ms * 1000;
            g_fault_hold[i].used = true;
            break;
        }
    }
    return true;
}
#endif

static bool med_hw_reap(void *ctx, struct nvme_cqe *cqe)
{
    bool got;

    med_crumb(CRUMB(CRUMB_REAP, 0)); /* the containment crumb stays set for a poll that finds nothing; g_hw_real_crumb says whether the hardware was touched */
#ifdef NVME_MED_FAULT
    if (med_fault_due(cqe))
        return true;
#endif
    got = g_hw_real->reap(ctx, cqe);
    if (got)
        g_hw_real_crumb = CRUMB(CRUMB_REAP, 0); /* a hidden completion (fault hook) was still read from the hardware */
#ifdef NVME_MED_FAULT
    if (got && med_fault_hide(cqe))
        return false;
#endif
    return got;
}

static struct nvme_med_hw g_hw_wrap = {.submit = med_hw_submit, .reap = med_hw_reap}; /* the real ops behind a breadcrumb */

/* Guest memory is the identity map of its IPAs and EL2 maps all DRAM write-back; the mediator calls these only after med_dma_ok on the exact range. */
static bool med_g_read(void *ctx, u64 pa, void *buf, u32 len)
{
    (void)ctx;
    memcpy(buf, (const void *)(uintptr_t)pa, len);
    return true;
}

static bool med_g_write(void *ctx, u64 pa, const void *buf, u32 len)
{
    (void)ctx;
    memcpy((void *)(uintptr_t)pa, buf, len);
    return true;
}

static u64 med_g_now(void *ctx)
{
    (void)ctx;
    return med_now_us();
}

#ifndef NVME_NO_WRITE
static void med_g_log(void *ctx, const char *line)
{
    char b[160];
    size_t n = strlen(line);

    (void)ctx;
    if (n > sizeof(b) - 1)
        n = sizeof(b) - 1;
    memcpy(b, line, n);
    b[n++] = '\n';
    lifeline_log_write(b, n);
}

static void med_g_sync(void *ctx, void *p, u32 len)
{
    (void)ctx;
    dc_civac_range(p, len);
}
#define MED_G_LOG med_g_log
#define MED_G_SYNC med_g_sync
#elif defined(NVME_REHEARSAL)
static void med_g_log(void *ctx, const char *line)
{
    (void)ctx;
    el2_nvme_reh_log(line); /* the rehearsal's own ring: nothing goes through the lifeline log */
}
#define MED_G_LOG med_g_log
#define MED_G_SYNC NULL
#else
#define MED_G_LOG NULL /* a NO_WRITE image has no write log and no commit step to sync */
#define MED_G_SYNC NULL
#endif

#ifdef NVME_GPT_VALIDATE
static bool med_ov_gpt(void *ctx, u64 lba, u8 *out4k)
{
    return med_gpt_read(ctx, lba, out4k);
}
static const struct med_overlay_ops g_ov_gpt = {&g_gpt, med_ov_gpt}; /* a staged GPT block is shown to the guest's READ until the commit or the revert */
#endif

static void med_g_spi(void *ctx, bool level)
{
    (void)ctx;
    asm volatile("dsb ish" ::: "memory"); /* the CQE and the doorbell-visible state before the guest can see the line */
    el2_vgic_spi_line(VANS_SPI_INTID, level);
}

/* Counters for `monitor nvme`: written under g_lock, the seqlock tells the debug core a write is open. */
static void med_publish(void)
{
    struct nvme_med_snap *p = nvme_s1_med_snap();
    const struct nvme_med_stats *s = nvme_med_stats(&g_med);
    u32 seq = p->seq;

    __atomic_store_n(&p->seq, seq + 1, __ATOMIC_RELEASE);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    p->on = 1;
    p->rd = s->rd, p->bytes = s->bytes, p->wr = s->wr, p->refused = s->refused, p->adm = s->adm, p->bad_dma = s->bad_dma;
    p->bad_op = s->bad_op, p->bad_tag = s->bad_tag, p->resets = s->resets, p->late = s->late, p->ignored = s->ignored;
    p->real_ans_touch = el2_guest_real_ans_touch(); /* the stage-2 hole counter of el2_guest.c is the one source */
    p->mmio_rd = s->mmio_rd, p->mmio_wr = s->mmio_wr, p->info_rd = s->info_rd, p->last_rd_off = s->last_rd_off, p->last_rd_val = s->last_rd_val;
    p->irq_up = s->irq_up, p->irq_down = s->irq_down, p->cqes = s->cqes, p->head_low = s->head_low, p->inflight_max = s->inflight_max, p->wdog = s->wdog;
    p->db_n = s->db_n, p->db_inflight_sum = s->db_inflight_sum, p->db_gap_n = s->db_gap_n, p->db_gap_sum_us = s->db_gap_sum_us, p->lat_n = s->lat_n, p->lat_sum_us = s->lat_sum_us;
    for (u32 i = 0; i < MED_QD_BUCKETS; i++)
        p->db_hist[i] = s->db_hist[i];
    p->db_gap_min_us = s->db_gap_min_us;
    p->maxlat_us = s->maxlat_us, p->bounce = s->bounce, p->dxe_wref = s->dxe_wref, p->pause = s->pause, p->resume = s->resume, p->serr = s->serr, p->serr_hw = s->serr_hw;
    p->hw_refused = nvme_hw_refused();
    p->serr_rec = g_serr_rec;
#ifdef NVME_NO_WRITE
    p->writes = NVME_MED_WRITES_NONE;
#else
    p->writes = (g_med.info.flags & VANS_INFO_WRITE_ENABLED) ? NVME_MED_WRITES_ON : NVME_MED_WRITES_OFF;
#endif
    p->flush_dropped = s->flush_dropped;
    strncpy(p->wdis, g_wdis_why, sizeof p->wdis - 1);
    p->dead_why = s->dead_why, p->held_n = s->held_n, p->cq_hw = s->cq_hw;
    for (u32 i = 0; i < 5; i++)
        p->late_why[i] = s->late_why[i];
    p->flags = (g_dead ? 1u : 0u) | (g_crashed ? 2u : 0u) | (g_hw_off ? 4u : 0u) | (g_shut ? 8u : 0u) | (nvme_med_is_dead(&g_med) ? 16u : 0u);
    p->csts = g_med.csts, p->inflight = g_med.inflight, p->orphan = g_med.orphan, p->done = g_med.done_mask, p->deferred = g_med.deferred_mask;
    p->iocq_tail = g_med.iocq_tail, p->iocq_head = g_med.iocq_head, p->ev_i = g_med.ev_i, p->ev_stop = g_med.ev_stop;
    p->ev_ptr = (u64)(uintptr_t)g_med.ev;
#ifdef NVME_REHEARSAL
    el2_nvme_reh_snap(&p->reh);
#endif
    strncpy(p->qline, nvme_med_qcreate_line(&g_med), sizeof p->qline - 1);
    __atomic_store_n(&p->seq, seq + 2, __ATOMIC_RELEASE);
}

bool el2_nvme_med_prepare(const struct med_range *ram, u32 n_ram, const struct med_range *resv, u32 n_resv)
{
    static const struct nvme_med_guest g = {NULL, med_g_read, med_g_write, med_g_spi, med_g_now, MED_G_LOG, MED_G_SYNC};
    static struct med_range all_resv[9]; /* the mediator keeps the pointer: it must outlive this call */
    struct med_window w = {0};
    const char *why = "";
    int wrc = -1;
    struct nvme_med_cfg c = {0};
    const u8 *idns = nvme_s1_idns_page();
    u8 *shadow = NULL;
    u64 nsze = 0;
    u32 lbads = 0, n = 0;
#ifdef NVME_REHEARSAL
    bool reh_armed = false;
#endif
    bool ok = n_resv < 8 && idns && nvme_s1_geometry(&nsze, &lbads) && lbads >= 9 && lbads <= 12 && med_ram_store_set(&g_ram, ram, n_ram);

    c.ram = g_ram.r;
    c.n_ram = g_ram.n;

    g_ticks_per_us = mrs(CNTFRQ_EL0) / 1000000;
    if (!g_ticks_per_us)
        g_ticks_per_us = 1;
    if (ok)
        shadow = memalign(4096, MED_SHADOW_BYTES);
    ok = ok && shadow;
    if (ok) {
        memset(shadow, 0, MED_SHADOW_BYTES);
        for (; n < n_resv; n++)
            all_resv[n] = resv[n];
        all_resv[n++] = (struct med_range){(u64)(uintptr_t)shadow, MED_SHADOW_BYTES}; /* the shadow PRP lists are EL2's: never a DMA target */
        c.resv = all_resv;
        c.n_resv = n;
        c.lba_bytes = 1u << lbads;
        c.nsze = nsze;
        nvme_s1_gpt_backup(&c.gpt_bak_first, &c.gpt_bak_last);
        c.idns = idns;
        c.shadow = shadow;
        c.shadow_pa = (u64)(uintptr_t)shadow;
        {
            struct med_window_cfg wc = {.first = NVME_WINDOW_FIRST,
                                        .last = NVME_WINDOW_LAST,
                                        .disk_guid = NVME_WINDOW_DISK_GUID,
                                        .esp = NVME_WINDOW_ESP_GUID,
                                        .win = NVME_WINDOW_WIN_GUID,
                                        .msr = NVME_WINDOW_MSR_GUID,
                                        .winre = NVME_WINDOW_WINRE_GUID,
                                        .apple_digest = NVME_WINDOW_APPLE_DIGEST,
                                        .apple_count = NVME_WINDOW_APPLE_COUNT,
                                        .lba_bytes = c.lba_bytes};

            wrc = nvme_s1_gpt_window(&wc, &w, &why);
        }
        /* shadow: the install slot's derive_window beside the old check, printed; the old check decides (dual build: both must agree) */
        wrc = obslot_boot_hw_window("nvme-med", wrc, &why, &w, NULL, false, nsze, c.lba_bytes, idns);
#ifndef NVME_NO_WRITE
        if (wrc == 0 && nvme_s1_gpt_raw() && nvme_s1_gpt_view()) {
            g_wmap = (struct wlog_map){.v = nvme_s1_gpt_view(), .raw = nvme_s1_gpt_raw(), .nsze = nsze, .win_first = w.first, .win_last = w.last};
            g_wagg.last_us = med_now_us();
            c.wmap = &g_wmap;
            c.wagg = &g_wagg;
#ifdef NVME_GPT_VALIDATE
            med_gpt_init(&g_gpt, nvme_s1_gpt_raw(), (struct gpt_win){w.first, w.last});
            all_resv[n++] = (struct med_range){(u64)(uintptr_t)g_gpt_buf, sizeof(g_gpt_buf)};
            c.n_resv = n;
            c.gpt = &g_gpt;
            c.gpt_buf = g_gpt_buf;
            c.gpt_buf_pa = (u64)(uintptr_t)g_gpt_buf;
            c.ov = &g_ov_gpt;
#endif
        }
#endif
    }
#ifdef NVME_REHEARSAL
    if (ok) {
        u64 rb, rs;

        /* classification needs the GPT S1 read; a refused window classifies against an empty one (everything outside the GPT is APPLE or FREE) */
        if (nvme_s1_gpt_raw() && nvme_s1_gpt_view()) {
            g_wmap = (struct wlog_map){.v = nvme_s1_gpt_view(), .raw = nvme_s1_gpt_raw(), .nsze = nsze, .win_first = wrc == 0 ? w.first : 1, .win_last = wrc == 0 ? w.last : 0};
            g_wagg.last_us = med_now_us();
            c.wmap = &g_wmap;
            c.wagg = &g_wagg;
        }
        reh_armed = el2_nvme_reh_arm(&c) && el2_nvme_reh_range(&rb, &rs);
        if (reh_armed && !c.wmap)
            printf("nvme-reh: NO classification (no S1 GPT): writes go to the overlay, totals and lines stay empty\n");
        if (reh_armed) {
            all_resv[n++] = (struct med_range){rb, rs}; /* the overlay, its gather buffer and the ring are EL2's: never a DMA target */
            c.n_resv = n;
        }
    }
#endif
    if (ok) {
        g_hw_real = nvme_hw_ops();
        g_hw_wrap.ctx = g_hw_real->ctx;
    }
    nvme_med_init(&g_med, &c, ok ? &g_hw_wrap : &(struct nvme_med_hw){0}, &g);
#ifdef NVME_GPT_VALIDATE
    printf("nvme-med: gpt-policy=validate\n");
#else
    printf("nvme-med: gpt-policy=refuse\n");
#endif
    g_window_ok = ok && wrc == 0;
    strncpy(g_window_reason, !ok ? "off" : wrc == 0 ? "ok" : why, sizeof g_window_reason - 1);
    if (!ok) {
        g_med.st.dead_why = 4;
        nvme_med_dead(&g_med); /* CSTS.CFS = 1, no hardware call: the guest sees a failed controller */
        g_dead = true;
        printf("nvme-med: off, no S1 record or no shadow pages\n");
    } else {
        if (wrc == 0) {
#ifdef NVME_NO_WRITE
            printf("nvme-med: window first=0x%lx last=0x%lx ok (not enabled: NO_WRITE build)\n", w.first, w.last);
#else
            nvme_med_set_window(&g_med, true, w.first, w.last);
            printf("nvme-med: window first=0x%lx last=0x%lx enabled\n", w.first, w.last);
#endif
        } else {
            printf("nvme-med: window REFUSED %s\n", why);
#ifndef NVME_NO_WRITE
            nvme_med_set_window(&g_med, false, 0, 0); /* the info page then has no write flag: the driver goes read-only */
            strncpy(g_wdis_why, why, sizeof g_wdis_why - 1);
            printf(NVME_MED_WDIS_FMT, g_wdis_why);
#endif
        }
#ifdef NVME_REHEARSAL
        if (reh_armed)
            printf("nvme-reh: armed cap=%u pages (%u MiB) window=0..0x%lx ring=%u KiB\n", EL2_NVME_REH_CAP_PAGES, (u32)NVME_REH_CAP_MIB, nsze - 1,
                   EL2_NVME_REH_RING_BYTES / 1024);
        else
            printf("nvme-reh: NOT armed, no reservation: the mediator serves no WRITE\n");
#endif
        printf("nvme-med: vans 0x%lx size 0x%lx intid %u cca %u tags %u shadow 0x%lx %lu KiB\n", (u64)VANS_IPA_BASE, (u64)VANS_SIZE,
               (u32)VANS_SPI_INTID, (u32)EL2_NVME_CCA, (u32)VANS_GUEST_TAGS, (u64)(uintptr_t)shadow, (u64)MED_SHADOW_BYTES / 1024);
        nvme_hw_set_quiet(true); /* from here on the hardware path and the RTKit receive path print nothing */
    }
    g_on = true;
    med_publish();
    asm volatile("dsb sy" ::: "memory");
    return ok;
}

bool el2_nvme_med_window_ok(const char **reason)
{
    if (reason)
        *reason = g_window_reason;
    return g_window_ok;
}

static bool med_in_window(u64 ipa)
{
    return ipa >= VANS_IPA_BASE && ipa < VANS_IPA_BASE + VANS_SIZE;
}

enum el2_vgic_abort_result el2_nvme_med_handle_dabort(struct el2_frame *f)
{
    struct el2_mmio_access acc;
    u64 ipa, val = 0;
    u32 off;

    if (!g_on)
        return EL2_VGIC_NOT_MINE;
    if (!el2_mmio_decode(f->esr, &acc)) {
        /* No ISV (a load/store pair, a writeback form): there is no register to answer from. Inside the window the access is refused and counted, never
         * emulated and never forwarded to the real ANS; the guest takes the abort. Elsewhere it is not ours. */
        if (!el2_abort_ipa(f, &ipa) || !med_in_window(ipa))
            return EL2_VGIC_NOT_MINE;
        med_lock();
        g_med.st.ignored++;
        med_unlock();
        return EL2_VGIC_GUEST_FAULT;
    }
    if (!el2_abort_ipa(f, &ipa))
        return EL2_VGIC_GUEST_FAULT; /* the stage-1 fault belongs to the guest */
    if (!med_in_window(ipa))
        return EL2_VGIC_NOT_MINE;
    off = (u32)(ipa - VANS_IPA_BASE);
    if (acc.write)
        val = acc.rt == 31 ? 0 : f->x[acc.rt] & (acc.size >= 8 ? ~0ULL : (1ULL << (8 * acc.size)) - 1);
    med_lock();
    g_med.poll_src = 3, g_med.poll_cpu = (u8)smp_id();
    g_last_off = off, g_last_size = acc.size, g_last_wr = acc.write, g_last_val = val, g_last_us = med_now_us(), g_last_cpu = (u32)smp_id();
    if (acc.write) {
        nvme_med_mmio_write(&g_med, off, acc.size, val); /* a size the register file does not have is counted there, never dropped silently */
    } else if (acc.size == 4 || acc.size == 8) {
        val = nvme_med_mmio_read(&g_med, off, acc.size);
    } else { /* a byte or halfword read: the containing dword, shifted */
        val = nvme_med_mmio_read(&g_med, off & ~3u, 4) >> (8 * (off & 3));
    }
    med_unlock();
    if (!acc.write && acc.rt != 31)
        f->x[acc.rt] = el2_mmio_extend(val, acc.size, acc.sign_extend, acc.wide);
    f->elr = el2_resume_elr(f->esr, f->elr); /* the one load/store is done: step past it */
    return EL2_VGIC_EMULATED;
}

bool el2_nvme_med_busy(void)
{
    return __atomic_load_n(&g_busy, __ATOMIC_RELAXED);
}

void el2_nvme_med_exit_poll(void)
{
    if (!el2_nvme_med_busy() || !med_trylock())
        return;
    if (!g_shut && !g_hw_off && !g_crashed) { /* after an absorbed SError the coprocessor is not touched again, not even by a core that read the busy hint just before */
        g_med.poll_src = 1, g_med.poll_cpu = (u8)smp_id();
        nvme_med_poll(&g_med, med_now_us());
    }
    med_unlock();
}

bool el2_nvme_med_wfi_poll(u64 deadline_ticks)
{
    bool got = false;

    while (!got && el2_nvme_med_busy() && (s64)(mrs(CNTPCT_EL0) - deadline_ticks) < 0) {
        if (__atomic_load_n(&g_lock, __ATOMIC_RELAXED) || !med_trylock())
            continue; /* another core is polling: its completion raises the SPI; look again */
        if (!g_shut && !g_hw_off && !g_crashed) {
            g_med.poll_src = 2, g_med.poll_cpu = (u8)smp_id();
            got = nvme_med_poll(&g_med, med_now_us()) != 0;
        }
        med_unlock();
    }
    return got;
}

void el2_nvme_med_tick(void)
{
    if (!g_on || !med_trylock())
        return;
    if (!g_shut && !g_dead && !g_hw_off) {
#if !defined(NVME_NO_WRITE) || defined(NVME_REHEARSAL)
        med_io_tick(&g_med, med_now_us());
#endif
        med_crumb(CRUMB(CRUMB_DRAIN, 0));
        nvme_hw_rtkit_drain();
        if (nvme_hw_crashed()) {
            g_med.st.dead_why = 1;
            nvme_med_dead(&g_med);
            g_crashed = true;
        }
    }
    med_publish();
    med_unlock();
}

void el2_nvme_med_system_off(void)
{
    if (!g_on || g_dead)
        return;
    med_lock();
    if (!g_shut) {
        g_med.st.dead_why = 2, g_med.poll_src = 4, g_med.poll_cpu = (u8)smp_id();
        nvme_med_dead(&g_med); /* a guest still running on another vCPU gets errors from here on, never a hardware access */
        g_shut = true;
        /* nvme_shutdown sends admin commands on tag 0 and reads the one IO CQ: no hardware tag may be in flight (an orphan counts). Bounded wait. */
        u64 end = mrs(CNTPCT_EL0) + 100000 * g_ticks_per_us;

        while (nvme_med_busy(&g_med) && !nvme_hw_crashed() && !g_hw_off && (s64)(mrs(CNTPCT_EL0) - end) < 0)
            nvme_med_poll(&g_med, med_now_us());
        /* a tag still in flight (the wait expired) or a dead RTKit: admin traffic would overlap live tags or wait on a coprocessor that cannot answer */
        if (!nvme_med_busy(&g_med) && !nvme_hw_crashed() && !g_hw_off)
            nvme_shutdown();
    }
    med_unlock();
}

void el2_nvme_med_exit_begin(void)
{
    u32 cpu = (u32)smp_id();

    if (cpu < MAX_CPUS)
        __atomic_store_n(&g_crumb[cpu], 0, __ATOMIC_RELAXED);
}

#define SERR_GRACE_US 5000u /* a dead ANS can fault the access of another core or a later access of the same exit; they arrive within microseconds of the first */

bool el2_nvme_med_serr(const struct el2_frame *f)
{
    u32 cpu = (u32)smp_id();
    u32 crumb = cpu < MAX_CPUS ? __atomic_load_n(&g_crumb[cpu], __ATOMIC_RELAXED) : 0;
    bool ours;

    if (!g_on || g_dead)
        return false;
    med_lock();
    if (g_hw_off) {
        ours = nvme_med_serr_late(&g_med, (u32)FIELD_GET(ESR_EC, f->esr), crumb, (s64)(mrs(CNTPCT_EL0) - g_serr_grace_end) < 0);
    } else {
        ours = nvme_med_serr(&g_med, (u32)FIELD_GET(ESR_EC, f->esr), crumb);
        if (ours) {
            struct nvme_hw_trace tr;
            u32 ps[2];

            nvme_hw_trace_get(&tr, ps); /* PMGR reads and a copy: nothing prints, nothing touches the coprocessor */
            nvme_serr_rec_build(&g_serr_rec, &tr, mrs(CNTPCT_EL0), g_ticks_per_us, ps);
            g_serr_rec.valid = 1, g_serr_rec.cpu = cpu, g_serr_rec.crumb = crumb, g_serr_rec.last_real = g_hw_real_crumb;
            g_hw_off = true;
            g_crashed = true;
            g_serr_grace_end = mrs(CNTPCT_EL0) + SERR_GRACE_US * g_ticks_per_us;
        }
    }
    if (ours)
        med_publish();
    med_unlock();
    if (cpu < MAX_CPUS)
        __atomic_store_n(&g_crumb[cpu], 0, __ATOMIC_RELAXED);
    return ours;
}

void el2_nvme_med_dump(void)
{
    const struct nvme_med_stats *st = nvme_med_stats(&g_med);

    if (!g_on)
        return;
    printf("nvme-med: dead=%u crashed=%u hw-off=%u shut=%u inflight=0x%x orphan=0x%x done=0x%x serr=%u serr-late=%u crumb=0x%x\n", g_dead, g_crashed, g_hw_off, g_shut,
           g_med.inflight, g_med.orphan, g_med.done_mask, st->serr, st->serr_late, g_crumb[smp_id() < MAX_CPUS ? smp_id() : 0]);
    printf("nvme-med: last real ANS access cpu %u crumb 0x%x (1 submit, 2 reap, 3 mailbox drain; low 16 bits: hardware tag) at %lu us\n", g_hw_last_cpu,
           g_hw_last_crumb, g_hw_last_us);
    if (g_serr_rec.valid)
        printf(NVME_MED_SERRREC_FMT, NVME_MED_SERRREC_ARGS(g_serr_rec));
    printf("nvme-med: last trap cpu %u %s off 0x%x size %u val 0x%lx at %lu us\n", g_last_cpu, g_last_wr ? "write" : "read", g_last_off, g_last_size,
           g_last_val, g_last_us);
}
