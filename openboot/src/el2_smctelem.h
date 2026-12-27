/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The EL2 side of the guest's SMC telemetry window (SMC_TELEM=1 images; smc_telem.h has the format and the sampler). The window sits above DRAM
 * (IPA 0x1F001300000, 4 KiB), stage 2 leaves it unmapped, and every guest access translation-faults to EL2, where a load is answered from the page
 * (smct_win_read) and a store is ignored. The sampler runs in the guard's host (cpuperf_svc_poll) on the guard's SMC engine, read-only.
 * Shim reason: Windows has no SMC driver; exit path: a native Windows SMC/thermal driver. */
#ifndef EL2_SMCTELEM_H
#define EL2_SMCTELEM_H

#include "el2_guest.h"
#include "el2_vgic.h"
#include "smc_telem.h"
#include "types.h"

/* Main core, EL1 launch, before cpuperf_boot (which hands the instance to the guard's host): stamps the page header and prints one `smctelem: window ...` line. */
void el2_smct_prepare(void);
/* NULL until el2_smct_prepare ran. */
struct smct *el2_smct(void);
/* Every vCPU's tick: true when one edge on SMCT_EV_INTID is due (smct_event_due). */
bool el2_smct_event_due(void);
/* The page's address for the mailbox (`monitor power`), 0 until el2_smct_prepare ran. */
u64 el2_smct_page_addr(void);
/* Any vCPU. EL2_VGIC_NOT_MINE outside the window; EL2_VGIC_EMULATED once a load was answered (a refused width or alignment reads 0, the guest is not faulted) or a store was dropped. */
enum el2_vgic_abort_result el2_smct_handle_dabort(struct el2_frame *f);
/* The deferred console line (the guard host's notes drain): one summary every 15 s, plus one line when the engine goes dead; at most one line per call. */
void el2_smct_notes(void);

#endif
