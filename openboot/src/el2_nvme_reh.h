/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

#ifndef EL2_NVME_REH_H
#define EL2_NVME_REH_H

#include "nvme_med.h"
#include "nvme_s1.h"
#include "types.h"

/* NVME_REHEARSAL=1 (the R1 image, an NVME_NO_WRITE build): the RAM overlay that takes every guest WRITE, the gather buffer of one command and the
 * 4 MiB text ring of the write log. One 2 MiB aligned reservation at the top of the UEFI window, outside the guest's map and on the mediator's resv
 * list. EL2 holds it until the machine resets; the image is never a default boot. */

#define EL2_NVME_REH_CAP_PAGES ((u32)NVME_REH_CAP_MIB * 256u)
#define EL2_NVME_REH_RING_BYTES (4u << 20)
#define EL2_NVME_REH_GATHER_BYTES (1u << 20)

/* Called from uefi_prepare with the window [win_base, win_base + *win_size) after the OBMEDIA reserve: cuts the reservation from its top and
 * shrinks *win_size. Idempotent for a second prepare. 0, or a negative value with a `nvme-reh: refused <reason>` line (the window would fall under
 * UEFI_WINDOW_MIN); then nothing is reserved. */
int el2_nvme_reh_reserve(u64 win_base, u64 *win_size);

/* The reservation: true and base/size, or false when none. */
bool el2_nvme_reh_range(u64 *base, u64 *size);

/* el2_nvme_med_prepare: initialises the overlay, the totals and the ring in the reservation and sets reh, reh_buf, wtot and ov of c. false when
 * nothing is reserved or the overlay refused its memory: the mediator then serves no WRITE and no window. */
bool el2_nvme_reh_arm(struct nvme_med_cfg *c);

/* nvme_med_guest.log: one line (no newline) appended to the ring. A full ring drops the line and counts it; it never wraps. Under the mediator lock. */
void el2_nvme_reh_log(const char *line);

/* The counters for `monitor nvme rehearsal`, under the mediator lock (inside nvme_med_snap's seqlock). */
void el2_nvme_reh_snap(struct nvme_reh_snap *s);

#endif
