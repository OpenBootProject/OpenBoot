/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: The Asahi Linux Contributors */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* Portions derived from m1n1, MIT, see openboot/LICENSE.MIT */

#ifndef SMC_H
#define SMC_H

#include "asc.h"
#include "rtkit.h"
#include "types.h"

typedef struct smc_dev smc_dev_t;

int smc_write_u32(smc_dev_t *smc, u32 key, u32 value);

smc_dev_t *smc_init(void);
void smc_shutdown(smc_dev_t *smc);

#define SMC_SHMEM_USE_LEN 32u /* bytes of the session window the read-only client may touch: the 32-byte read bound of smc_proto.h (design choice; the window check covers 64, design.md 21.4) */

#ifdef SMC_INIT_PROBE /* from build/dbg_cfg.h: the includer includes dbg/dbg_config.h first (smc.c, cpuperf_boot.c) */
/* The cpuperf SMC session (design.md section 21; plan task BS-4). Shim reason: Windows has no Apple DVFS or SMC driver; exit
 * path: stage 2 (ACPI CPPC with EL2-backed registers), later a native Windows driver. */
#include "smc_engine.h"
/* src: enum smc_sess_src, why: enum smc_sess_why (smc_session.h); first_id: the engine's first message ID; dropped: other-endpoint
 * messages the own recipe popped; win: the session window (also the refused one for why WINDOW); elapsed_us from the call. */
struct smc_sess_result { u8 src, why, first_id; u32 dropped; u64 win, elapsed_us; };
/* Opens the cpuperf SMC session once per boot (design.md section 21). Boot core only, after input_handover. Returns the engine
 * transport, or NULL (r->why says why). Never touches the ASC page 0x28c600000, never calls RTKit, allocates nothing. */
const struct smc_xport *smc_session_open(struct smc_sess_result *r);
u32 *smc_session_other_ep(void);   /* &transport.other_ep for the status page (NULL before a successful open) */
#endif

#endif
