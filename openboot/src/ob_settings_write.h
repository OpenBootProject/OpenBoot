/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * The settings writer (design Am1.3, write path): OpenBoot's own variables (GUID FD403708-..., ob-*) go into the Mac's NVRAM by the altboot
 * method, through the one commit function of bootmac.c. It cannot name an Apple variable: every var must carry OB_NV_GUID and a name
 * that starts with "ob-", else OBW_REFUSED before the flash is read. And it writes nothing at all unless the build says so: the gate
 * flag OB_SETTINGS_WRITE (default 0; hardware gate N2 builds with 1 after the maintainer's go) makes every call OBW_REFUSED otherwise.
 */

#ifndef OB_SETTINGS_WRITE_H
#define OB_SETTINGS_WRITE_H

#include "dbg/dbg_config.h"
#include "nvram_build.h"
#include "ob_settings.h"
#include "types.h"

#ifndef OB_SETTINGS_WRITE
#define OB_SETTINGS_WRITE 0
#endif

enum { OBW_OK = 0, OBW_NOOP = 1, OBW_STOP = -1, OBW_FAILED = -2, OBW_WEDGED = -3, OBW_LATCHED = -4, OBW_REFUSED = -5 };

/* own_token true: plan and write in one call (the menu, the failure path). false: token 0 plans and prints the token, the plan's
 * token writes (the monitor). OBW_STOP: the plan was refused, nothing written; FAILED / WEDGED: the write or its read back failed
 * (every later NVRAM action is LATCHED until the SoC is reset). out gets the lines of the plan and of the result. */
int ob_settings_commit(const struct nvb_var *vars, u32 n, u64 token, bool own_token, char *out, size_t max);

/* The boot's settings with this boot's writes applied (Am1.3: the ADT copy is stale after a write): ob_settings_boot() until a
 * write of this boot succeeded, then the settings parsed from the bank that write verified. */
const struct ob_settings *ob_settings_now(void);

#endif
