/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* AGX_FWBOOT=1: the main-core hardware glue of `agxfw` (agx_fwboot.h): guarded MMIO, the counter, the EL2-readability gate, a heap
 * pool and the live ADT's /arm-io/sgx regions. Called only from the monitor's mailbox handler (dbg_main.c) in MAINLOOP, before any
 * guest. Shim reason / exit path: agx_fwboot.h. */
#ifndef AGX_FWBOOT_HW_H
#define AGX_FWBOOT_HW_H

#include "types.h"

enum { AGXFW_BOOT = 1, AGXFW_POLL, AGXFW_STAT, AGXFW_LOG, AGXFW_DUMP, AGXFW_DEVCTL, AGXFW_DMRING, AGXFW_NOP, AGXFW_KICK, AGXFW_GPUON, AGXFW_KERN, AGXFW_RECOVER, AGXFW_RENDER, AGXFW_PWRSRC, AGXFW_DVFS, AGXFW_STOP, AGXFW_RESTART };

/* Runs one sub-command; arg is the poll time in ms for AGXFW_POLL (1..10000); AGXFW_DUMP prints arg2 (1..0x1000) bytes at PA arg as
 * 32-bit words when every page is EL2-readable (read only, its own text, not the log). text gets the one-line answer. *log_addr / *log_len: the
 * part of the log this call added (the whole log for AGXFW_LOG), for the debug core to print. Returns 0, or a negative status when the
 * sub-command was refused or the ladder stopped (the text and the log say why). */
int agx_fwboot_cmd(u32 sub, u64 arg, u64 arg2, char *text, size_t cap, u64 *log_addr, u64 *log_len);
/* AGXFW_STOP: arg = mode (0 soft, 1 full), arg2 = 1 forced; AGXFW_RESTART: arg = the boot word, arg2 = mode (agx_fwboot.h agx_fwboot_stop; the stop is orderly) */
/* true once a boot attempt may have written registers: a guest must not be launched in this boot */
bool agx_fwboot_attempted(void);

#endif
