/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The pure half of the boot reset-reason breadcrumbs (boot_crumbs_core.h). */

#include "boot_crumbs_core.h"
#include <stdio.h>
#include <string.h>

int crumb_fmt_pmu(char *buf, size_t n, const struct crumb_pmu *p)
{
    int w;

    if (!p->ok)
        return snprintf(buf, n, "reset: pmu scratchpad not read: %s", p->why);
    w = snprintf(buf, n, "reset: pmu 0x%x scratch 0x%x:", p->sid, p->scrpad);
    for (int i = 0; i < CRUMB_SCRATCH_LEN && w >= 0 && (size_t)w < n; i++)
        w += snprintf(buf + w, n - w, " %02x", p->b[i]);
    if (w >= 0 && (size_t)w < n)
        w += snprintf(buf + w, n - w, " (boot_stage=%02x error_count=%u error_stage=%02x boot_state=%02x)", p->b[1], p->b[2], p->b[3], p->b[15]);
    return w;
}

int crumb_fmt_iboot(char *buf, size_t n, const char *which, const char *prop, u32 len, bool tail)
{
    char text[CRUMB_SHOW_MAX + 1];
    u32 l = 0, from = 0, show;
    bool cut = false;

    if (!prop)
        return snprintf(buf, n, "reset: iboot breadcrumbs %s: not in /chosen", which);
    while (l < len && prop[l])
        l++;
    if (!l)
        return snprintf(buf, n, "reset: iboot breadcrumbs %s: empty", which);
    show = l;
    if (l > CRUMB_SHOW_MAX) {
        show = CRUMB_SHOW_MAX;
        cut = true;
        if (tail)
            from = l - CRUMB_SHOW_MAX;
    }
    for (u32 i = 0; i < show; i++) {
        unsigned char c = (unsigned char)prop[from + i];

        text[i] = c >= 0x20 && c < 0x7f ? (char)c : '.';
    }
    text[show] = 0;
    return snprintf(buf, n, "reset: iboot breadcrumbs %s (%u B): %s%s%s", which, len, cut && tail ? "..." : "", text, cut && !tail ? "..." : "");
}
