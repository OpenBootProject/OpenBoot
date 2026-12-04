/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The firmware's side of obslot_boot.h: where the bytes come from on the real machine (the package at _payload_start, /chosen, the sideload handover
 * page and the debug region) and the call the two window prepare paths make. Not host-testable (ADT, DRAM); everything it decides is in obslot_boot.c. */

#ifndef OBSLOT_BOOT_HW_H
#define OBSLOT_BOOT_HW_H

#include "types.h"
#include "nvme_med_guard.h"

struct ob_accept;

/* where the forward record lies in the boot-args page: behind the sideload handover record (SL_REC_OFF + SL_REC_SIZE = 0x3f40) */
#define OBSLOT_FWD_REC_OFF 0x3f80u

/* Once per boot (later calls do nothing): the slot of this boot (obslot_boot_init), its console lines. Called early in main, after sideload_inherit_init. */
void obslot_boot_hw_init(void);

/* The parent's side of a sideload handover (sideload_handover_agents): leaves the authoritative slot in the debug region and the record in the boot-args page;
 * a zero record when there is nothing to leave. */
void obslot_boot_hw_forward(void);
/* The same handover with `noslot`: a zero record, nothing left in the debug region (the next image reads src=none). Less authority, never more. */
void obslot_boot_hw_withhold(void);

/* The one call of a window prepare path, after S1 read the GPT: derive_window of the authoritative slot on the live disk (obslot_window_*), the stored accept digest
 * included. Prints the `slot: window=` line and the `nvme: slot window=` banner. 0: *w (and *w2, disabled when the slot names no second window) is the window, and in a write
 * build it is handed to the latch (obslot_boot_latch). -1: nothing opens (no slot, a slot of another install or disk, a changed Apple set, a sideload-shadow slot...):
 * *w and *w2 are disabled and *why names the reason. path: "nvme-med" or "ans-native". idns: the Identify Namespace page (NGUID at +104, EUI-64 at +120). w2 may be NULL. */
int obslot_boot_hw_window(const char *path, const char **why, struct med_window *w, struct med_window *w2, u64 nsze, u32 lba_bytes, const u8 *idns);

/* true once obslot_boot_hw_window has run in this boot (the window and its ESP are then known, or refused). */
bool obslot_boot_hw_window_decided(void);

/* The 1-based number of that ESP in the live partition array (0: none). */
u32 obslot_boot_hw_window_esp_part(void);

/* The unique GUID of the ESP inside this boot's window (derive_window's esp_out): true with it in esp when the decision opened a window and the area holds an ESP. This is
 * the only source of the internal Windows ESP: nothing about it is compiled in. */
bool obslot_boot_hw_window_esp(u8 esp[16]);

/* The Apple-entry accept state of the last window decision (ob_menu_accept_eval on the live GPT S1 read, the stored ob-apple-accept read once): what the menu shows when
 * the launch of the internal system was refused. NULL before any window decision. The stored digest also feeds that same decision (obslot_window_accept): the next boot
 * after an accept opens the slot's window. */
const struct ob_accept *obslot_boot_hw_accept(void);

#endif
