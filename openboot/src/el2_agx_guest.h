/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* AGX_GUEST=1: the EL2 glue of the launch gate (task H, DESIGN.md sections 4, 6, 7). All the decisions are agx_guest.c's (pure, host-tested); this file
 * only collects what the launch already knows, runs the GFX power step (the `agxpwr` sequence, dbg_agxpwr_run, no other register write), prints and
 * returns. It is called once from el2_guest_launch_uefi, after the stage-2 holes are built and the GPU forwarder rows are installed, before the guest's
 * first entry. Never host-compiled: it needs the debug-core power code, the exception guard, the ADT, stage 2 and the launch globals.
 *
 * Call order in el2_guest_launch_uefi:
 *   el2_agx_guest_begin();                         start of the unmap sequence: forget the hole list of an earlier launch attempt
 *   el2_agx_guest_hide(base, size, name, must);    for every range stage 2 hides or protects, as it is hidden
 *   el2_agx_guest_check(adt, s2_mapped, s2);       gate + power step + stage-2 self-check; 0 = launch, nonzero = refused (the lines are printed) */

#ifndef EL2_AGX_GUEST_H
#define EL2_AGX_GUEST_H

#include "types.h"
#include "agx_guest.h"

/* Forgets the recorded ranges. */
void el2_agx_guest_begin(void);
/* Records a range stage 2 hides or protects. must_be_unmapped: it must read as unmapped in the built tables (the self-check walks it); false for the
 * ranges that are only protected (the EL2 image and heap) or whose hiding the launch tolerates failing today (TZ pages, DCP pool). More than the
 * room records an overflow, which refuses the launch. */
void el2_agx_guest_hide(u64 base, u64 size, const char *name, bool must_be_unmapped);
/* The gate. Returns 0 to launch. Nonzero: refused, the reason is on the console (`agx guest gate: REFUSED: ...`); the caller parks the core as it does for
 * every other refusal at this point (no guest has run). */
int el2_agx_guest_check(const void *adt, agx_s2_mapped_fn s2_mapped, void *s2_ctx);

/* The guest reset policy (agx_guest.h): true after a launch whose gate allowed (el2_agx_guest_check returned 0), false before and after a refused attempt. */
bool el2_agx_guest_owns_gpu(void);
/* Prints the policy line for a guest reset request (AGX_GRESET_REQ_*) when the guest owns the GPU; nothing otherwise. Prints only: the reset / park / NOT_SUPPORTED itself
 * is the existing PSCI code's, which the caller runs next. */
void el2_agx_guest_reset_note(int req);
/* guest_psci's hook: the function id of the guest's hvc; prints the RESET2 line when it is a SYSTEM_RESET2 (the PSCI call itself is the existing code's). Kept out of guest_psci so that
 * tests/dbg_host/check_nvme_quiet.sh, which pins the RESET2 name out of that function, still reads it. */
void el2_agx_guest_psci_note(u64 fid);

#endif
