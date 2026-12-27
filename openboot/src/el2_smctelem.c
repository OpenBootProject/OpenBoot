/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The EL2 side of the guest's SMC telemetry window; see el2_smctelem.h. Shim reason: Windows has no SMC driver; exit path: a native Windows
 * SMC/thermal driver. Lock-free: the page is written by one host (the guard's, under its own serialisation) with a seqlock and atomic words; the
 * trap handler only loads. */
#include "dbg/dbg_config.h"
#ifdef SMC_TELEM
#include "el2_smctelem.h"
#include <stdio.h>
#include "el2_guest_cfg.h" /* el2_resume_elr */
#include "el2_mmio.h"
#include "smc_proto.h"
#include "utils.h"

#ifndef SMC_TELEM_GPU_PWR_KEY
#define SMC_TELEM_GPU_PWR_KEY ""
#endif

static struct smct_page g_page __attribute__((aligned(4096)));
static struct smct g_t;
static bool g_ready;
static u32 g_reads, g_writes, g_bad, g_said_dead;
static u64 g_note_ms;

static u64 clock_ms(void)
{
    return ticks_to_msecs(get_ticks()); /* the guard host's clock (cpuperf_boot.c now_ms): the sampler's stamps and the freshness test use one base */
}

void el2_smct_prepare(void)
{
    smct_init(&g_t, &g_page, SMC_TELEM_GPU_PWR_KEY);
#ifdef SMC_TELEM_BATT_CAP
    smct_add_battery_capacity(&g_t);
#endif
    __atomic_thread_fence(__ATOMIC_RELEASE);
    g_ready = true;
    printf("smctelem: window 0x%lx size 0x%lx, %u keys (read-only), gpu power key '%s'\n", (u64)SMCT_WIN_BASE, (u64)SMCT_WIN_SIZE, g_page.nent,
           SMC_TELEM_GPU_PWR_KEY[0] ? SMC_TELEM_GPU_PWR_KEY : "none");
}

struct smct *el2_smct(void)
{
    return g_ready ? &g_t : NULL;
}

bool el2_smct_event_due(void)
{
    return g_ready && smct_event_due(&g_t, clock_ms());
}

u64 el2_smct_page_addr(void)
{
    return g_ready ? (u64)(uintptr_t)&g_page : 0;
}

enum el2_vgic_abort_result el2_smct_handle_dabort(struct el2_frame *f)
{
    struct el2_mmio_access acc;
    u64 ipa, val = 0;

    if (!el2_mmio_decode(f->esr, &acc))
        return EL2_VGIC_NOT_MINE;
    if (!el2_abort_ipa(f, &ipa))
        return EL2_VGIC_GUEST_FAULT; /* the stage-1 fault belongs to the guest */
    if (ipa < SMCT_WIN_BASE || ipa >= SMCT_WIN_BASE + SMCT_WIN_SIZE)
        return EL2_VGIC_NOT_MINE;
    if (acc.write) {
        __atomic_fetch_add(&g_writes, 1u, __ATOMIC_RELAXED); /* read-only window: a store is dropped */
    } else {
        if (!g_ready || !smct_win_read(&g_t, clock_ms(), (u32)(ipa - SMCT_WIN_BASE), acc.size, &val)) {
            val = 0;
            __atomic_fetch_add(&g_bad, 1u, __ATOMIC_RELAXED);
        }
        __atomic_fetch_add(&g_reads, 1u, __ATOMIC_RELAXED);
        if (g_ready)
            smct_guest_read(&g_t);
        if (acc.rt != 31)
            f->x[acc.rt] = el2_mmio_extend(val, acc.size, acc.sign_extend, acc.wide);
    }
    f->elr = el2_resume_elr(f->esr, f->elr);
    return EL2_VGIC_EMULATED;
}

static u32 ch(u32 c)
{
    return (g_page.valid_mask >> c) & 1u ? g_page.ch[c] : 0u;
}

#ifdef SMC_TELEM_DUMP
/* SMC_TELEM_DUMP=1 (hardware discovery runs): every entry of the page, 8 per console line, one line per call at most 250 ms apart, a full pass every 10 s. Keys that were never read are skipped. */
static void dump_rows(u64 now)
{
    static u32 row;
    static u64 last_ms, pass_ms;
    char line[160], key[5];
    u32 n = 0, len = 0;

    if (row == 0 && pass_ms && now - pass_ms < 10000u)
        return;
    if (last_ms && now - last_ms < 250u)
        return;
    last_ms = now ? now : 1;
    if (row == 0)
        pass_ms = last_ms;
    line[0] = 0;
    while (row < g_page.nent && n < 8) {
        const struct smct_entry *e = &g_page.ent[row++];

        if (!(e->flags & SMCT_EF_SEEN))
            continue;
        smc_fourcc_str(e->key, key);
        len += (u32)snprintf(line + len, sizeof(line) - len, " %s=%s%d.%03d%s", key, e->milli < 0 ? "-" : "", (int)((e->milli < 0 ? -(s64)e->milli : e->milli) / 1000),
                             (int)((e->milli < 0 ? -(s64)e->milli : e->milli) % 1000), (e->flags & SMCT_EF_VALID) ? "" : "!");
        n++;
    }
    if (n)
        printf("smctelem: dump%s\n", line);
    if (row >= g_page.nent)
        row = 0;
}
#endif

void el2_smct_notes(void)
{
    u64 now = clock_ms();
    u32 flags;

    if (!g_ready)
        return;
#ifdef SMC_TELEM_DUMP
    dump_rows(now);
#endif
    flags = __atomic_load_n(&g_page.flags, __ATOMIC_RELAXED);
    if ((flags & (SMCT_F_DEAD | SMCT_F_NOENG)) && !g_said_dead) {
        g_said_dead = 1;
        printf("smctelem: engine %s, telemetry invalid (flags 0x%x, ok %u err %u to %u)\n", (flags & SMCT_F_DEAD) ? "dead" : "absent", flags, g_page.reads_ok,
               g_page.reads_err, g_page.timeouts);
        return;
    }
    if (g_note_ms && now - g_note_ms < 15000u)
        return;
    if (!(flags & SMCT_F_LIVE) && g_note_ms)
        return; /* nothing read yet: stay quiet after the first line */
    g_note_ms = now ? now : 1;
    printf("smctelem: ok %u err %u to %u busy %u | gpu %u.%u C cpu %u.%u C fan %u/%u rpm psys %u mW (dK/rpm/mW 0 = invalid, mask 0x%x) guest reads %u bad %u wr %u\n",
           g_page.reads_ok, g_page.reads_err, g_page.timeouts, g_page.busy, ch(SMCT_CH_GPU) ? (ch(SMCT_CH_GPU) - 2732) / 10 : 0,
           ch(SMCT_CH_GPU) ? (ch(SMCT_CH_GPU) - 2732) % 10 : 0, ch(SMCT_CH_CPU) ? (ch(SMCT_CH_CPU) - 2732) / 10 : 0, ch(SMCT_CH_CPU) ? (ch(SMCT_CH_CPU) - 2732) % 10 : 0,
           ch(SMCT_CH_FAN0), ch(SMCT_CH_FAN1), ch(SMCT_CH_PSYS), g_page.valid_mask, g_reads, g_bad, g_writes);
}
#else
typedef int el2_smctelem_not_built;
#endif
