/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

#include "hold_decide.h"

bool hold_decide(const struct hold_in *in, enum hold_verdict *out)
{
    u32 connect_ms = in->connect_ms ? in->connect_ms : HOLD_CONNECT_MS;
    u32 hs_ms = in->handshake_ms ? in->handshake_ms : HOLD_HANDSHAKE_MS;

    if (in->hpm_debugusb) { /* the host is there even when its USB2 never reached dwc3: no bus reset is needed, and no window is waited for */
        *out = HOLD_DEBUG;
        return true;
    }
    if (in->plug_known && !in->plug_present) {
        *out = HOLD_DARK;
        return true;
    }
    if (!in->reset_seen) {
        if (in->now_ms < connect_ms)
            return false;
        *out = HOLD_DARK;
        return true;
    }
    if (in->hs_required && !in->hs_seen) { /* a host reset the bus but may be a hub or a charger-side host that never opens the port */
        if (in->now_ms - in->reset_ms < hs_ms)
            return false;
        *out = HOLD_DARK;
        return true;
    }
    *out = HOLD_DEBUG; /* a host reset the bus: it is there, and nothing more is waited for */
    return true;
}

enum dbg_core_action hold_debug_core_action(enum hold_verdict v)
{
    return v == HOLD_DARK ? DBG_CORE_NOT_STARTED : DBG_CORE_START;
}
