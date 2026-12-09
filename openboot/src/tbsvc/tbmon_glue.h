/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* tbmon_glue.h: main-core platform glue of the `tb` monitor command (TB_MON=1 builds only, see tbmon.h).
 *
 * Which core: the main core. The command needs the ADT, OpenBoot's SPMI driver and its PMGR code, all of which live on the main core; the
 * debug core's guarded MMIO is not usable here, so every access goes through exc_guard (a faulting access is skipped and counted, the
 * way dbg_inline.c does it). Same place as `nvram` (powers qspi through the main core's pmgr code) and `hpm`.
 */
#ifndef TBSVC_TBMON_GLUE_H
#define TBSVC_TBMON_GLUE_H

#include <stddef.h>

/* Run the words after `tb` (`hpm 2 0x1a 4`, `ps`, with TB_MON_WRITE `h3 2`, `h4a 2`, `off 2`); the reply text goes to out.
 * Returns 0 when a reply was written (a FAIL verdict is still a reply), a negative errno for a bad command line. */
int tbmon_glue_run(const char *text, char *out, size_t cap);

#ifdef TB_DP_VIDEO
/* The monitor's main loop between commands: the DP video session's idle service (soc/<soc>/tbmon_dp.c); nothing when none is attached. */
void tbmon_glue_idle(void);
#endif

#endif
