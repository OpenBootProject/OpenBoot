/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* AGX_EXT=1: the EL2 glue of the GPU AIC->vGIC forwarder (agx_irqfwd.c). The table lives here for the guest's life; the take
 * path (el2_agx_irq_take / el2_agx_event) is quiet by construction like el2_usbpt_fwd.c: it prints, allocates, waits and takes
 * no lock of its own (the only lock is the vGIC lock inside el2_vgic_spi_line_now), and its one AIC write is the forwarder's own
 * MaskSet semantics, never a GPU register. */

#ifndef EL2_AGX_FWD_H
#define EL2_AGX_FWD_H

#include "agx_irqfwd.h"
#include "types.h"

/* Built once at the launch (el2_guest.c), before the first guest entry; immutable afterwards. Rows: 2800/140, 2463/141,
 * 2465/142 (SAPT latched). The AIC 450 drain row is NOT installed: no proven KMD ring-ready event exists, so with_450 stays
 * false until S1-C (or a later task) proves one; agx_fwd_default_rows(t, true) and agx_ext_fill(DRAIN_ROW_LIVE) are the tested
 * gates that keep 143 disabled. */
extern struct agx_fwd_table el2_agx_tbl;

#ifdef AGX_GUEST
/* AGX_GUEST: one console line with the AIC CONFIG word (read only, el2_agx_guest.c); called by el2_agx_fwd_install before the table is installed. */
void el2_agx_guest_aic_report(void);
#endif

/* Installs the table into the vGIC (el2_vgic_set_agx_table). One line to the console; nothing else. */
void el2_agx_fwd_install(void);

/* el2_guest_irq's first step when AGX_EXT=1 and USBPT is not compiled in: the single AIC event read, then el2_agx_event.
 * True: a row's event was taken and is now a raised vGIC line. With USBPT=1 the USBPT take calls el2_agx_event itself on a
 * foreign event, so one event is never read twice. */
bool el2_agx_irq_take(void);

/* The raise half for an event another path already read (el2_usbpt_fwd.c's fallback): classify against the AGX table and raise
 * the row's SPI line. True when the event was an AGX row's. */
bool el2_agx_event(u32 event);

#endif
