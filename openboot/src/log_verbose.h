/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The runtime verbose switch of the console log (monitor `log verbose <subsystem> on|off`). A normal successful boot prints milestones and errors only; the per-event,
 * periodic and per-step traces of a subsystem are printed while its bit is set here. The mask is one word in the main image (log_verbose.c); the main core publishes its
 * address in the mailbox (dbg_mbox.h log_verbose) and the debug core's monitor writes it. Every reader is a plain load: no call, no print, no allocation, so the input
 * core's driver (check_mtp_quiet.sh) may read it. */
#ifndef LOG_VERBOSE_H
#define LOG_VERBOSE_H

#include "types.h"

#define LV_MTP 1u /* the MTP coprocessor driver: HID events and counts, RTKit messages, ASC/DART traces */
#define LV_USB 2u /* the usb-drd2 bring-up: the announced steps and the per-step results */
#define LV_DOCKCH 4u /* the dockchannel monitor transport (MON_DOCKCHANNEL): the once-a-second `dockch:` line, every packet line, the rxtrace */
#define LV_ALL (LV_MTP | LV_USB | LV_DOCKCH)

extern volatile u32 log_verbose_mask;

static inline bool lv_on(u32 bits)
{
    return (log_verbose_mask & bits) != 0;
}

static inline bool lv_same(const char *a, const char *b)
{
    while (*a && *a == *b)
        a++, b++;
    return !*a && !*b;
}

/* Pure: the bit of a subsystem name ("mtp", "usb", "dockch", "all"), 0 for any other string. */
static inline u32 lv_bits(const char *name)
{
    if (lv_same(name, "mtp"))
        return LV_MTP;
    if (lv_same(name, "usb"))
        return LV_USB;
    if (lv_same(name, "dockch"))
        return LV_DOCKCH;
    if (lv_same(name, "all"))
        return LV_ALL;
    return 0;
}

#endif
