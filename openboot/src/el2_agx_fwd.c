/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* AGX_EXT=1: the take half of the GPU AIC->vGIC forwarder; el2_vgic.c holds the vGIC-side hooks. Split from it like
 * el2_usbpt_fwd.c so the quiet rules are visible in one place. The AIC IACK read acks the event and automasks the vector
 * (measured at Gate P1 run 3, the same AIC the USBPT forwarder runs on), so a taken row needs no explicit MaskSet. */

#include "el2_agx_fwd.h"

#include "dbg/dbg_config.h" /* AGX_GUEST, AGX_GUEST_FW1_IRQ: defined only via build/dbg_cfg.h */
#include "aic.h"
#include "el2_vgic.h"
#include "el2_vcpu.h"
#ifdef USBPT
#include "el2_usbpt.h"
#endif
#ifdef MEMDVFS_GPU
#include "memdvfs.h"
#endif

struct agx_fwd_table el2_agx_tbl;

void el2_agx_fwd_install(void)
{
    /* 450 stays out: no proven KMD ring-ready event (S1-A); the tested gate is agx_fwd_default_rows with_450 = false. */
    if (agx_fwd_default_rows(&el2_agx_tbl, false) != 0) {
        /* a programming error (static table): the GPU loses its lines, the boot does not */
        printf("!!! agx: forwarder rows refused, GPU interrupts disabled\n");
        return;
    }
#ifdef AGX_GUEST
    /* task H, DESIGN.md section 3: the AIC enable state as the forwarder finds it, read (no write) before el2_vgic_set_agx_table sets CONFIG.ENABLE once */
    el2_agx_guest_aic_report();
#endif
    el2_vgic_set_agx_table(&el2_agx_tbl);
    printf("agx: fwd rows 2800/2463/2465 -> 140/141/142 (450 drain row disabled)\n");
#ifdef AGX_GUEST_FW1_IRQ
    printf("agx: fwd rows gfx1-asc 2801/2802/2803/2804 -> 144/145/146/147 (level, roles UNKNOWN)\n");
#endif
}

bool el2_agx_event(u32 event)
{
    const struct agx_fwd_row *row;

    if (!el2_agx_tbl.n || !aic)
        return false;
    if (agx_fwd_event_classify(&el2_agx_tbl, event, aic->max_irq, &row) != AGX_EV_ROW)
        return false;
    AGX_STAT(&el2_usbpt_stat.agx_take[row - el2_agx_tbl.row]);
#ifdef MEMDVFS_GPU
    __atomic_add_fetch(&memdvfs_gpu_irq_count, 1, __ATOMIC_RELAXED); /* PERF.md section 10: the memory floor's GPU-busy input */
#endif
    /* automask = 1 on this AIC (the IACK above masked the vector): the line rise is the whole take. The EOI side is
     * el2_vgic.c's fold: LINE0 then, for LEVEL rows only, MaskClr. */
    el2_vgic_spi_line_now(row->intid, true);
    return true;
}

bool el2_agx_irq_take(void)
{
    u32 ev;

    if (!el2_agx_tbl.n || !aic)
        return false;
    ev = aic_ack();
    if (!ev)
        return false;
    return el2_agx_event(ev);
}
