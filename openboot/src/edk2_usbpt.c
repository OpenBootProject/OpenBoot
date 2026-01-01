/* SPDX-License-Identifier: (GPL-2.0-or-later OR BSD-2-Clause-Patent) */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
#include "edk2_usbpt.h"
#include <string.h>

void edk2_usbpt_mtp_fill(OPENBOOT_USBPT_EXTENSION *r, UINT32 port, UINT64 base, UINT64 size, UINT32 intid, UINT32 flags)
{
    memset(r, 0, sizeof(*r));
    r->Header.Type = OPENBOOT_EXT_USBPT;
    r->Header.Size = sizeof(*r);
    r->Version = OPENBOOT_USBPT_VERSION;
    r->Kind = OPENBOOT_USBPT_KIND_MTP;
    r->Port = port;
    r->Intid = intid;
    r->Base = base;
    r->Size = size;
    r->Cca = 0;
    r->Hid = OPENBOOT_USBPT_HID_OBHD0001;
    r->Flags = flags;
}

UINT32 edk2_usbpt_mtp_flags(UINT32 kbd_ready, UINT32 tp_loaded, bool debug_link)
{
    return (kbd_ready ? OPENBOOT_USBPT_MTP_KBD_READY : 0) | (tp_loaded ? OPENBOOT_USBPT_MTP_TP_LOADED : 0) |
           (debug_link ? OPENBOOT_USBPT_MTP_DEBUG_LINK : 0);
}
