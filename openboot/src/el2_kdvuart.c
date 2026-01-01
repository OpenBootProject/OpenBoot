/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The EL2 side of the guest's virtual PL011; see el2_kdvuart.h. One lock for the register model (several vCPUs can reach the port); the host side (the
 * debug core) takes none, kdvuart.c orders its accesses by the ring indices. No console output on the data path: a debug session moves kilobytes. */

#include "el2_kdvuart.h"
#include <stdio.h>
#include "arm_cpu_regs.h"
#include "cpu_regs.h"
#include "dbg/dbg_main.h"
#include "dbg/dbg_mbox.h"
#include "el2_guest_cfg.h" /* el2_resume_elr */
#include "el2_mmio.h"
#include "kdvuart.h"
#include "string.h"
#include "utils.h"
#include "vx_lock.h"

#ifndef KD_VUART_SUBTYPE
#define KD_VUART_SUBTYPE KDV_SUBTYPE_PL011
#endif

static struct kdv_page g_page ALIGNED(4096);
static u32 g_lock;
static bool g_ready;

static u64 now_ms(void)
{
    u64 per_ms = mrs(CNTFRQ_EL0) / 1000;

    return mrs(CNTPCT_EL0) / (per_ms ? per_ms : 1);
}

void el2_kdvuart_prepare(void)
{
    volatile struct dbg_mbox *mb = dbg_main_mbox();

    g_lock = 0;
    kdv_init(&g_page, KD_VUART_SUBTYPE);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    g_ready = true;
    if (mb)
        mb->kd_vuart = (u64)(uintptr_t)&g_page; /* write-back memory: written before the clean in the launch */
    printf("kdvuart: window 0x%lx size 0x%lx subtype 0x%x, page 0x%lx (rx %u tx %u bytes)\n", (u64)KDV_BASE, (u64)KDV_SIZE, (u32)KD_VUART_SUBTYPE,
           (u64)(uintptr_t)&g_page, KDV_RX_SIZE, KDV_TX_SIZE);
}

enum el2_vgic_abort_result el2_kdvuart_handle_dabort(struct el2_frame *f)
{
    struct el2_mmio_access acc;
    u64 ipa, val = 0;
    u32 off;

    if (!g_ready)
        return EL2_VGIC_NOT_MINE;
    if (!el2_mmio_decode(f->esr, &acc))
        return EL2_VGIC_NOT_MINE;
    if (!el2_abort_ipa(f, &ipa))
        return EL2_VGIC_GUEST_FAULT; /* the stage-1 fault belongs to the guest */
    if (ipa < KDV_BASE || ipa >= KDV_BASE + KDV_SIZE)
        return EL2_VGIC_NOT_MINE;
    off = (u32)(ipa - KDV_BASE);
    if (acc.write)
        val = acc.rt == 31 ? 0 : f->x[acc.rt] & (acc.size >= 8 ? ~0ULL : (1ULL << (8 * acc.size)) - 1);
    vx_lock(&g_lock);
    if (acc.write)
        kdv_write(&g_page, off, acc.size, (u32)val, now_ms());
    else
        val = kdv_read(&g_page, off, acc.size, now_ms());
    vx_unlock(&g_lock);
    if (!acc.write && acc.rt != 31)
        f->x[acc.rt] = el2_mmio_extend(val, acc.size, acc.sign_extend, acc.wide);
    f->elr = el2_resume_elr(f->esr, f->elr); /* the one load/store is done: step past it */
    return EL2_VGIC_EMULATED;
}
