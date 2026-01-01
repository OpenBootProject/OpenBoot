/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

#include "ob_cmdline.h"
#include "string.h"

bool ob_cmdline_get(const char *cmdline, const char *key, char *val, u32 cap)
{
    u32 klen = strlen(key);
    const char *p = cmdline;

    while (*p) {
        const char *end;
        u32 vlen;

        while (*p == ' ')
            p++;
        for (end = p; *end && *end != ' '; end++)
            ;
        if ((u32)(end - p) > klen && !strncmp(p, key, klen) && p[klen] == '=') {
            vlen = (u32)(end - p) - klen - 1;
            if (vlen + 1 > cap)
                return false;
            memcpy(val, p + klen + 1, vlen);
            val[vlen] = 0;
            return true;
        }
        p = end;
    }
    return false;
}

bool ob_cmdline_any(const char *cmdline)
{
    for (const char *p = cmdline; *p; p++)
        if ((p == cmdline || p[-1] == ' ') && !strncmp(p, "ob.", 3))
            return true;
    return false;
}

#ifndef DBG_HOST
#include "xnuboot.h"

const char *ob_boot_cmdline(void)
{
    static char line[CMDLINE_LENGTH_RV3 + 1];
    const char *src = cur_boot_args.rv1.cmdline; /* the three revisions start at the same offset, they differ in length */
    u32 max = cur_boot_args.revision <= 1   ? CMDLINE_LENGTH_RV1
              : cur_boot_args.revision == 2 ? CMDLINE_LENGTH_RV2
                                            : CMDLINE_LENGTH_RV3;
    u32 n = 0;

    while (n < max && src[n]) {
        line[n] = src[n];
        n++;
    }
    line[n] = 0;
    return line;
}
#endif
