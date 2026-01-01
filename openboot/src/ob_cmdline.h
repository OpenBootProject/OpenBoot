/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The ob.* tokens of the boot command line (ob.fd=staged, ob.boot=menu, ob.target=auto|internal|removable|menu). */

#ifndef OB_CMDLINE_H
#define OB_CMDLINE_H

#include "types.h"

/* Tokens are separated by spaces; key matches a whole token up to '='. First match wins. false when there is none or the value
 * (with its NUL) does not fit in cap: absent, never truncated. */
bool ob_cmdline_get(const char *cmdline, const char *key, char *val, u32 cap);

/* true when any token starts with "ob.": a test override of this boot, so the stored settings are not used. */
bool ob_cmdline_any(const char *cmdline);

/* Device: the command line of cur_boot_args, whatever its revision (a NUL-terminated copy, empty when iBoot passed none). */
const char *ob_boot_cmdline(void);

#endif
