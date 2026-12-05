// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Mailbox echo policy (E§4.2): the IOP queue fills unless syslog type 5 and ioreport type 8/0xC messages are echoed.
 * Nothing else is ever sent; this is the same rule as mtp_rtkit_handle in openboot/src/ui_mtp_core.c. */
#include "obhid.h"

enum { EP_SYSLOG = 2, EP_IOREPORT = 4 };

int obhid_mbox_reply(uint32_t ep, uint64_t msg, uint64_t *reply)
{
    uint32_t type = (uint32_t)(msg >> 52);

    if ((ep == EP_SYSLOG && type == 5) || (ep == EP_IOREPORT && (type == 8 || type == 0xC))) {
        *reply = msg;
        return 1;
    }
    return 0;
}
