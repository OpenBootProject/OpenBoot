/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* tbmon_glue_int.h: the pieces tbmon_glue.c shares with the write side (tbmon_w.c, TB_MON_WRITE=1). Not for dbg_main.c: tbmon.h and hpm_arm_core.h both define struct hpm_trace. */
#ifndef TBSVC_TBMON_GLUE_INT_H
#define TBSVC_TBMON_GLUE_INT_H

#include <stddef.h>
#include <stdint.h>
#include "tbmon.h"

/* Guarded 32-bit MMIO: 0 and *v, or -1 when the access faulted (and then nothing was done). */
int tbmon_glue_rd32(uint64_t addr, uint32_t *v);
int tbmon_glue_wr32(uint64_t addr, uint32_t v);

#ifdef TB_MON_WRITE
/* The write side (TB_MON_WRITE=1), implemented per SoC in tbmon_w.c next to the PHY and PMGR tables: 1 when `text` starts with h3, h4a or off. */
int tbmon_w_is_cmd(const char *text);
int tbmon_w_run(const char *text, char *out, size_t cap);
#endif
#ifdef TB_DP_VIDEO
/* The DP video verbs (TB_DP_VIDEO=1), implemented per SoC in tbmon_dp.c: 1 when `text` starts with dpx or tmu. */
int tbmon_dp_is_cmd(const char *text);
int tbmon_dp_run(const char *text, char *out, size_t cap);
void tbmon_dp_idle(void);
#endif

/* The platform table of the read-only checks (read32_safe over the guard, the HPM transport of ports 2 and 3). */
const struct tbmon_plat *tbmon_glue_plat(void);

#endif
