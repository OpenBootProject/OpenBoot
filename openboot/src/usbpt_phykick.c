/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* See usbpt_phykick.h. Pure. */

#include "usbpt_phykick.h"

bool usbpt_phykick_due(u32 prev1, u32 cur1, u32 prev2, u32 cur2)
{
    bool usb2_gone = (prev1 & USBPT_PORTSC_CCS) && !(cur1 & USBPT_PORTSC_CCS);
    bool usb3_gone = (prev2 & USBPT_PORTSC_CCS) && !(cur2 & USBPT_PORTSC_CCS);

    if ((cur1 & USBPT_PORTSC_CCS) || (cur1 & USBPT_PORTSC_PR))
        return false;
    if (usb3_gone && (cur2 & USBPT_PORTSC_PR))
        usb3_gone = false;
    return usb2_gone || usb3_gone;
}

u64 usbpt_phykick_run_at(u64 request_due, u64 last, u64 gap_ticks)
{
    return last && last + gap_ticks > request_due ? last + gap_ticks : request_due;
}
