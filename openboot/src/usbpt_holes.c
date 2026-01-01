/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* Hole list and launch check of the identity DART table (usbpt_holes.h). Pure: only what usbpt_dart.c calls. */

#include "usbpt_holes.h"

#define PAGE USBPT_DART_PAGE

int usbpt_holes_build(const struct usbpt_range *owned, u32 n, u64 win_base, u64 win_size, struct usbpt_range *out, u32 max)
{
    u64 win_end = win_base + win_size;
    u32 m = 0;

    if (!win_size || win_end < win_base)
        return -1;
    for (u32 i = 0; i < n; i++) {
        u64 a = owned[i].base & ~(PAGE - 1), b = (owned[i].base + owned[i].size + PAGE - 1) & ~(PAGE - 1);
        u32 j;

        if (!owned[i].size || b <= win_base || a >= win_end)
            continue;
        if (a < win_base)
            a = win_base;
        if (b > win_end)
            b = win_end;
        if (m == max)
            return -1; /* a merge below can only shrink the list; the plan counts the input, so a 33rd disjoint range is an overflow */
        j = m++;
        for (; j && out[j - 1].base > a; j--)
            out[j] = out[j - 1];
        out[j].base = a;
        out[j].size = b - a;
    }
    {
        u32 k = 0;

        for (u32 i = 0; i < m; i++) {
            if (k && out[k - 1].base + out[k - 1].size >= out[i].base) {
                u64 end = out[i].base + out[i].size;

                if (end > out[k - 1].base + out[k - 1].size)
                    out[k - 1].size = end - out[k - 1].base;
            } else {
                out[k++] = out[i];
            }
        }
        return (int)k;
    }
}

int usbpt_holes_check(const void *buf, u64 buf_size, u64 buf_pa, u64 win_base, u64 win_size, const struct usbpt_range *owned, u32 n_owned,
                      const struct usbpt_range *s2h, u32 n_s2h, u32 *which)
{
    struct usbpt_range holes[USBPT_HOLES_MAX], in_win[USBPT_HOLES_MAX];
    u32 nin = 0;
    int nh;

    for (u32 i = 0; i < n_owned; i++)
        if (usbpt_dart_mapped_in(buf, buf_size, buf_pa, &owned[i], 1)) {
            *which = i;
            return USBPT_HOLES_E_OVERLAP;
        }
    for (u32 i = 0; i < n_s2h; i++)
        if (usbpt_dart_mapped_in(buf, buf_size, buf_pa, &s2h[i], 1)) {
            *which = n_owned + i;
            return USBPT_HOLES_E_OVERLAP;
        }
    nh = usbpt_holes_build(owned, n_owned, win_base, win_size, holes, USBPT_HOLES_MAX);
    if (nh < 0) {
        *which = 0;
        return USBPT_HOLES_E_OVERLAP;
    }
    /* the hidden ranges inside the window, each clipped to it (the part outside is no DART business) */
    for (u32 i = 0; i < n_s2h && nin < USBPT_HOLES_MAX; i++) {
        u64 a = s2h[i].base, b = s2h[i].base + s2h[i].size;

        if (!s2h[i].size || b <= win_base || a >= win_base + win_size)
            continue;
        if (a < win_base)
            a = win_base;
        if (b > win_base + win_size)
            b = win_base + win_size;
        in_win[nin].base = a;
        in_win[nin].size = b - a;
        nin++;
    }
    {
        int c = usbpt_dart_holes_cover(in_win, nin, holes, (u32)nh);

        if (c) {
            *which = n_owned + (c > 0 ? (u32)(c - 1) : 0);
            return USBPT_HOLES_E_OVERLAP;
        }
    }
    return 0;
}
