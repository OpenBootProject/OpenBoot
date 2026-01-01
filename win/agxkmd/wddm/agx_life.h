// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Firmware life cycle of a Windows host of the agxkmd core: the start decision (BOOT / ATTACH / REFUSE), the ATTACH to a running firmware from the descriptor in the hypervisor's reserved range, and the DETACH that
 * leaves the firmware quiesced with a sealed descriptor behind it. The WDDM glue (agx_wddm.c) uses it. It is the port of the same code in sys/agx_sys.c (agxsys_desc_alive .. agxsys_detach), which stays
 * as it is: agxsys is hardware-proven and is not switched to this file until a hardware run can compare them (M1-PREP.md, "what was ported"). Both sit on the same shared pieces: core/agx_attach.c (descriptor
 * capture / check / adopt), wddm/agx_os_wdm.c (reserved-range pool, persistent log page), core/agx_gpu_light.c (start inputs). Windows-only code: built with the EWDK, not run on the host.
 * PASSIVE_LEVEL everywhere. Log lines carry the prefix "agxkmd:". */
#ifndef AGX_LIFE_H
#define AGX_LIFE_H

#include "agx.h"
#include "agx_attach.h"
#include "agx_dsm.h"
#include "agx_gpu.h"
#include "agx_gpu_light.h"
#include "agx_os_wdm.h"

#define AGX_LIFE_ACK_WAIT_US 500000u /* per quiesce / resume ack, as agxsys */

struct agx_life {
    _Bool pers;     /* the reserved range is mapped and the allocator takes its blocks from it */
    _Bool attached; /* this start attaches to the running firmware (queue setup is not sent again) */
    _Bool detached; /* the detach ran */
    uint32_t cycle; /* detach count of the descriptor this instance attached to (0 = booted) */
    size_t pool_high_start;
    const struct agx_desc *desc; /* the descriptor in the range (valid while the range is mapped) */
    uint32_t stop_step;
    volatile long hw_up; /* resources are taken: StopDevice / RemoveDevice / Unload run the stop once */
    uint64_t rslot_pa; /* the pool block that carries the parked render slots (desc.rslot_pa of the descriptor this instance attached to, or made by its own detach): one block for the whole chain of instances */
    struct agx_gpu_rctx_pool *rpool; /* run5: the render-context pool whose parked slots the descriptor carries over (set by AddDevice) */
    void *snap; /* AGX_LOGBUF_PAGE bytes the detach copies the final log page into (after the DETACHED line, before the mirror is disarmed), or NULL */
};

uint64_t agx_life_now_us(void);
_Bool agx_life_asc_run(struct agx_gpu *g, agx_os_wdm *w, unsigned role);

/* The start decision. Maps the reserved range (pair 6 of the _DSM table: regions->base[AGX_RG_DATA_SHARED_RW]), validates the descriptor and the guard words, arms the persistent log page and
 * sets l->pers / attached / desc. Returns AGX_OK = BOOT or ATTACH decided (l->attached says which; *winram_top is raised to cover the range), AGX_EPOLICY = REFUSE (the firmware runs and there
 * is nothing to attach to: a second cold start spins; nothing was touched). `tag` is the build tag logged once. */
agx_status agx_life_decide(struct agx_gpu *g, agx_os_wdm *w, const struct agx_regions *rg, struct agx_life *l, uint64_t *winram_top, const char *tag);

/* ATTACH: the same wiring as a boot, then the descriptor's structures, the quiesced firmware woken (AP_PWR_STATE on), the rings bound. Nothing is booted. */
agx_status agx_life_attach(struct agx_gpu *g, agx_os_wdm *w, const struct agx_regions *rg, struct agx_life *l, const struct agx_gpu_light_cfg *cfg);

/* Why a detach must not happen now (NULL = it may). */
const char *agx_life_detach_refusal(struct agx_gpu *g, agx_os_wdm *w, const struct agx_life *l);
_Bool agx_life_ring_inflight(struct agx_gpu *g, agx_os_wdm *w);

/* DETACH: quiesce both roles, capture and seal the descriptor into the range, unmap what the firmware cannot reach. TRUE = the firmware is left quiesced with a valid descriptor; FALSE = the device is as it
 * was (the caller falls back to the old teardown, which keeps every block). The poll timer is already stopped; the ISR/DPC side is disarmed here (agx_rtkit_rx_disarm) BEFORE anything is quiesced, which is
 * the WDDM equivalent of agxsys's interrupt disconnect: dxgkrnl owns the interrupt object, so what the driver can do is make its ISR a no-op (it returns FALSE without a register access once disarmed). */
_Bool agx_life_detach(struct agx_gpu *g, agx_os_wdm *w, const struct agx_regions *rg, struct agx_life *l, const char *via);

#endif
