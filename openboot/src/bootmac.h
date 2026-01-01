/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * Read-only look at the NOR NVRAM and at the APFS volume groups (docs/boot-macos.md, phase 1). Main
 * core code behind the monitor commands `nvram` and `bootvol`: each fills out with a few greppable
 * lines and returns 0, or a negative value when it could not read what it reports (the text then
 * says why). nvram and bootvol write nothing, to the NOR, the NVMe or NVRAM; altboot, phase 2, writes
 * alt-boot-volume into an inactive NVRAM bank, and only with the token its own plan printed.
 */

#ifndef BOOTMAC_H
#define BOOTMAC_H

#include "nvram_build.h"
#include "types.h"

int bootmac_cmd_nvram(char *out, size_t max);
int bootmac_cmd_bootvol(char *out, size_t max);
/* Phase 2: token 0 plans the one-shot alt-boot-volume write and prints the token, the token of that plan
 * writes it (the next bank of the NVRAM ring only, then a read back). */
int bootmac_cmd_altboot(u64 token, char *out, size_t max);

/* Phase 3, the boot-menu entry: the same plan and write as altboot, in one call with that plan's own token (no
 * window between them). 0 when alt-boot-volume holds the macOS value afterwards (written and read back, or it
 * already did); out has the lines altboot prints. r says what to tell the maintainer. */
#define BOOTMAC_RM_STOP   (-1) /* the plan refused: nothing was written */
#define BOOTMAC_RM_FAILED (-2) /* the write or the read back after it failed */
#define BOOTMAC_RM_WEDGED (-3) /* a NOR transfer failed: the controller state is unknown until the SoC is reset */

#define BOOTMAC_RM_NOOP    1   /* nvram_commit only: every variable already holds its value, nothing was written */
#define BOOTMAC_RM_REFUSED (-5) /* nvram_commit only: a variable ab_vars_ok() refuses (not OpenBoot's, or the settings gate is off) */
#define BOOTMAC_RM_LATCHED (-4) /* nvram_commit only: an earlier write or transfer of this boot failed, nothing is touched until a reset */

struct bootmac_restart {
    int bank;        /* the bank that was written, -1 when nothing was */
    u32 gen;         /* its generation */
    const char *why; /* one line for a negative return */
    const u8 *img;   /* nvram_commit: the bank as written and read back, valid until the next commit; NULL when nothing was written */
    u32 img_len;
};

int bootmac_restart_macos(char *out, size_t max, struct bootmac_restart *r);

/* The one NVRAM commit (the only call of nor_write_span): the altboot method for any variables ab_vars_ok() allows, as altboot and
 * the settings writer (ob_settings_write.c) both call it. A compact copy of the active bank goes into the next bank of the ring
 * with generation + 1, the magic last, then a whole-bank read back and a post-check that every record not in vars is as it was.
 * tag prefixes every line of out ("altboot", "obset"); hint is the command a plan's token is given to ("<hint> 0x%08x"). With
 * token 0 and not own_token it only plans. 0 written and verified, BOOTMAC_RM_NOOP, _STOP, _FAILED, _WEDGED, _LATCHED, or
 * BOOTMAC_RM_REFUSED (a variable ab_vars_ok() refuses, before the flash is read). */
struct nvram_commit_req {
    const char *tag, *hint;
    const struct nvb_var *vars;
    u32 n;
    u64 token;
    bool own_token;
};

int nvram_commit(const struct nvram_commit_req *q, char *out, size_t max, struct bootmac_restart *r);

#endif
