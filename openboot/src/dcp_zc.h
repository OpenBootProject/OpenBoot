/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * The zero-copy GOP's one hardware sequence (make DCP_ZC=1; the default image does not link it):
 * RTKit bring-up of the DCP, the AFK ring on endpoint 0x23, OPEN, get_hpd, a DART map of the
 * framebuffer in dart-dcp SID 23 and dart-disp0 SID 0, set_power(1), swap_begin / swap_set_layer /
 * swap_end to that framebuffer. It is dcp_probe.c's proven path (probes 2e-2g) without the
 * experiments, and never swaps back. Every wait is bounded and the whole run has one 15 s budget.
 *
 * On any failure the run stops and sends nothing further; swap_end is never sent after an earlier
 * failure, so the panel keeps iBoot's surface.
 */

#ifndef DCP_ZC_H
#define DCP_ZC_H

#include "types.h"
#include "dbg/dbg_config.h" /* OB_DCP_FLIP, OB_DCP_FLIP_FAST, USBPT, WLAN_BOOT, AGX_GUEST: build/dbg_cfg.h */

struct dcpzc_result {
    bool swapped;    /* swap_end was accepted with retcode 0: the panel scans out fb_iova */
    u64 fb_pa;       /* the framebuffer as passed */
    u64 fb_iova;     /* where it is mapped in both DARTs (0 until the map phase ran) */
    u64 pool_pa;     /* the 4 MiB DCP pool: ioreport, syslog, AFK ring, command buffers, DART tables */
    u64 pool_size;
    u32 swap_id;     /* swap_begin's id */
    int fail_step;   /* 0 on success, else the step that failed (dcp_zc_run returned -fail_step) */
    u64 elapsed_ms;
};

/* The failing step numbers, in run order */
enum {
    DCPZC_STEP_ARGS = 1,
    DCPZC_STEP_POOL,       /* 2 */
    DCPZC_STEP_SETUP,      /* 3 ADT, both DARTs' registers, the ASC */
    DCPZC_STEP_PMAP,       /* 4 the pool's buffer area into dart-dcp */
    DCPZC_STEP_HELLO,      /* 5 */
    DCPZC_STEP_BOOT,       /* 6 EPMAP, buffer requests, the single AP_PWR_STATE */
    DCPZC_STEP_RING,       /* 7 START_EP 0x23, RBEP_INIT .. START */
    DCPZC_STEP_ANNOUNCE,   /* 8 */
    DCPZC_STEP_OPEN,       /* 9 */
    DCPZC_STEP_HPD,        /* 10 */
    DCPZC_STEP_TIMING,     /* 11 get_timing_modes, retcode 0 */
    DCPZC_STEP_COLOR,      /* 12 get_color_modes, retcode 0 */
    DCPZC_STEP_FBMAP,      /* 13 */
    DCPZC_STEP_POWER,      /* 14 */
    DCPZC_STEP_SWAP_BEGIN, /* 15 */
    DCPZC_STEP_SET_LAYER,  /* 16 */
    DCPZC_STEP_SWAP_END,   /* 17 */
};

/* fail_step 17 is ambiguous: a swap_end reply that timed out leaves swapped false, but the DCP may have committed
 * the swap anyway (the panel then scans fb_iova). A caller must not read swapped == false as "the panel still shows
 * the iBoot surface"; the fallback keeps writing that surface, and the panel content may simply be stale. */

/* Runs the sequence once and returns 0 with r->swapped set, or -step with nothing further sent. r may be
 * NULL. fb_pa is 16 KiB aligned DRAM, stride at least width * 4, at most 32 MiB. A second call returns
 * the first call's outcome without touching the DCP. */
int dcp_zc_run(u64 fb_pa, u32 width, u32 height, u32 stride, struct dcpzc_result *r);

/* The first run's result, NULL before it */
const struct dcpzc_result *dcp_zc_state(void);

#ifdef OB_DCP_FLIP
/* Display stage 2B (dcp_flip.h): the hypercall EL2_HVC_FID_DCP_FLIP. op = x1, a = x2..x6; returns x0 (DCPF_OK or DCPF_E_*), out =
 * x1..x6 (all 0 on an error). guest_ram(pa, size): the whole range is RAM the guest's stage 2 maps (MAP refuses anything else).
 * *raise: the caller raises one edge on DCPF_INTID after the return. Any vCPU; waits only for another vCPU inside the service. */
s64 dcp_flip_hvc(u64 op, const u64 a[5], u64 out[6], bool (*guest_ram)(u64 pa, u64 size), bool *raise);
/* Every vCPU's CNTHP tick: one try-locked, non-blocking poll once the guest opened the service; true: raise DCPF_INTID. */
bool dcp_flip_tick(void);
#ifdef OB_DCPX
/* R-D7: the longest time a vCPU held the flip lock (ns, EL2 counter), for the monitor's `dcpx` */
u64 dcp_flip_lock_hold_max_ns(void);
#endif
#endif

/* OB_DCP_FLIP_FAST (DISPLAY.md 10.8): the DCP mailbox interrupt (AIC 1046, dcp_flip.h DCPF_I2A_IRQ_INDEX) is consumed by EL2 only
 * where the one AIC reader of the image offers foreign events to it: el2_usbpt_irq_take of a USBPT build, in both of its branches
 * (passed port or none; the no-port branch exists for WLAN_BOOT + AGX_GUEST). Every other build pipelines the swap and polls from
 * the tick, and never unmasks the vector (an unmasked level line nobody takes is a storm). */
/* OB_DCP_FLIP_IRQ takes the same interrupt without the pipelined swap: the commands go one by one as from the tick, each in the poll that took the reply before it. */
#if (defined(OB_DCP_FLIP_FAST) || defined(OB_DCP_FLIP_IRQ)) && defined(USBPT) && defined(WLAN_BOOT) && defined(AGX_GUEST)
#define DCPF_IRQ_PATH 1
/* the interrupt is armed (the guest opened the service and the vector is unmasked) */
bool dcp_flip_irq_armed(void);
/* An AIC event read by the image's AIC reader (the read acked it and masked the vector). false: not the DCP's line, offer it on.
 * true: taken; the reply poll ran (or a busy service left the vector masked for the next poll), *raise: pulse DCPF_INTID. */
bool dcp_flip_irq_event(u32 event, bool *raise);
struct dcp_flip_irq_stat {
    u32 vec, takes, busy;
    bool armed, parked, on;
    u32 swaps, asked, gone, lost; /* the flip core's own counters */
};
void dcp_flip_irq_stat(struct dcp_flip_irq_stat *st);
/* the monitor's switch, until the next boot; get: armed and on */
void dcp_flip_irq_set(bool on);
bool dcp_flip_irq_get(void);
#endif

#endif
