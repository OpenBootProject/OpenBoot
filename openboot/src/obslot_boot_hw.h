/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The firmware's side of obslot_boot.h: where the bytes come from on the real machine (the package at _payload_start, /chosen, the sideload handover
 * page and the debug region) and the call the two window prepare paths make. Not host-testable (ADT, DRAM); everything it decides is in obslot_boot.c. */

#ifndef OBSLOT_BOOT_HW_H
#define OBSLOT_BOOT_HW_H

#include "types.h"
#include "nvme_med_guard.h"
#ifndef DBG_HOST
#include "dbg/dbg_config.h" /* OB_DUAL_ENFORCE */
#endif

struct ob_accept;

#ifndef OB_DUAL_ENFORCE
#define OB_DUAL_ENFORCE 0
#endif

/* where the forward record lies in the boot-args page: behind the sideload handover record (SL_REC_OFF + SL_REC_SIZE = 0x3f40) */
#define OBSLOT_FWD_REC_OFF 0x3f80u

/* Once per boot (later calls do nothing): the slot of this boot (obslot_boot_init), its console lines. Called early in main, after sideload_inherit_init. */
void obslot_boot_hw_init(void);

/* The parent's side of a sideload handover (sideload_handover_agents): leaves the authoritative slot in the debug region and the record in the boot-args page;
 * a zero record when there is nothing to leave. */
void obslot_boot_hw_forward(void);

/* The one call of a window prepare path, after the old check (and its second window, if the path has one) ran. old_rc 0: *w (and *w2) the old window; else *why the old
 * reason. Prints the `shadow:` line. In a write build it hands the window that stands to the latch (obslot_boot_latch). Shadow build (default): returns old_rc, changes
 * nothing. Dual build (OB_DUAL_ENFORCE=1): returns -1 with *w, *w2 disabled and *why = "dual: ..." unless the slot and the old check agree on an authoritative slot.
 * path: "nvme-med" or "ans-native". idns: the Identify Namespace page (NGUID at +104, EUI-64 at +120). */
int obslot_boot_hw_window(const char *path, int old_rc, const char **why, struct med_window *w, struct med_window *w2, bool old_has_win2, u64 nsze, u32 lba_bytes,
                          const u8 *idns);

/* The Apple-entry accept state of the last window decision (ob_menu_accept_eval on the live GPT S1 read, the stored ob-apple-accept read once): what the menu shows when
 * the launch of the internal system was refused. NULL before any window decision. The stored digest also feeds that same decision (obslot_shadow_accept): the next boot
 * after an accept opens the slot's window, and the old check, while it exists, must still agree in a dual build. */
const struct ob_accept *obslot_boot_hw_accept(void);

#endif
