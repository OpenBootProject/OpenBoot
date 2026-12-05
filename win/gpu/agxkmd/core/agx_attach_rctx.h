// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Detach / attach of the PARKED render contexts of the pool (agx_gpu_rctx_pool), see agx_attach.h struct agx_desc_rslot. The Windows driver calls these two around agx_desc_capture /
 * agx_attach_adopt so that an in-place replace of the driver after a render context existed finds the slot again instead of registering new firmware channels. */
#ifndef AGX_ATTACH_RCTX_H
#define AGX_ATTACH_RCTX_H
#include "agx_attach.h"
#include "agx_gpu.h"

/* the stop, step 1, BEFORE the descriptor's pool fields are read (agx_desc_capture): make the slot block (struct agx_desc_rslots) when a slot is parked and *ext_pa is 0 (no block of an earlier
 * capture). The block is a pool allocation: made after the fields were read it lies past the pool end the descriptor records, the next instance cannot adopt it and its allocator overwrites it
 * (M2-PREP 41, "ATTACH adopted 1 parked render context(s): status 5"). AGX_OK (also when nothing is needed) or AGX_ENOMEM (logged). */
agx_status agx_desc_rctx_reserve(struct agx_gpu *g, const struct agx_gpu_rctx_pool *p, uint64_t *ext_pa);
/* the stop, step 2, after agx_desc_capture: fill the block *ext_pa from the pool: every slot in state PARKED. Allocates nothing. A slot that is LIVE / ORPHAN / BROKEN, or that names a page outside
 * the descriptor's pool [pool_pa, pool_pa + max(pool_used, pool_high)), is not carried (logged with the PA and the range); a block outside that range carries nothing. d->rslot_* are set; call
 * before agx_desc_seal. Returns the number of slots carried; p->carried = their mask. A buffer outside the pool is carried with the CPU address of its kept block (round 27). */
unsigned agx_desc_capture_rctx(struct agx_desc *d, struct agx_gpu *g, struct agx_gpu_rctx_pool *p, uint64_t *ext_pa);
/* the pool bytes the next instance resumes at (agx_os_wdm_pool_enable's `used`): max(pool_used, pool_high), raised over a slot block that an older driver left just past that end */
uint64_t agx_desc_pool_resume(const struct agx_desc *d);
/* rebuild the parked slots (pool state PARKED, rc, rc->rnd, g->uctx[ctx - 1]) from the block; nothing is sent to the firmware, nothing allocated. Needs agx_attach_adopt done (g->ksm, g->uat).
 * A slot that cannot be adopted (a page outside the pool, a bad record) is dropped: zeroed and quarantined (BROKEN) for this instance, logged with the PA and the pool range; the others are adopted.
 * An unusable block (size, outside the pool, checksum) drops every slot (all stay FREE). Returns AGX_OK when every carried slot was adopted, else the first failure; *dropped (may be NULL) = slots
 * dropped. A failure is never a reason to fail the start: the caller logs it and goes on. */
agx_status agx_attach_adopt_rctx(const struct agx_desc *d, struct agx_gpu *g, struct agx_gpu_rctx_pool *p, unsigned *dropped);
#endif
