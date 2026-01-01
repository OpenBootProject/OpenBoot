/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* OpenBoot's settings from the ADT: iBoot hands the kernel a whole v3 NVRAM bank in /chosen nvram-proxy-data (design Am1.3), so
 * reading them touches no flash. */

#include "adt.h"
#include "ob_settings.h"

const struct ob_settings *ob_settings_boot(void)
{
    static struct ob_settings s;
    static bool done;

    if (!done) {
        int node = adt_path_offset(adt, "/chosen");
        u32 len = 0;
        const void *bank = node >= 0 ? adt_getprop(adt, node, "nvram-proxy-data", &len) : NULL;

        if (bank) {
            ob_settings_parse(bank, len, &s); /* in place: the bank is parsed where iBoot left it */
        } else {
            s.store = OBST_NOPROP;
        }
        done = true;
    }
    return &s;
}
