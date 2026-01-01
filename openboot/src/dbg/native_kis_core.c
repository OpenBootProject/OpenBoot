/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The policy of the native KIS service: the map plan, the state machine and the state names (native_kis_core.h). */

#include "dbg/native_kis_core.h"
#include "dbg/dbg_rsmdart.h"
#include "sideload.h"
#include <string.h>

const char *native_map_plan(u64 win_base, u64 win_size, struct native_map *m)
{
    memset(m, 0, sizeof(*m));
    if (!win_size)
        return "no window";
    if ((win_base | win_size) & (SL_WINDOW_ALIGN - 1))
        return "window not 16 KiB aligned";
    if (win_size < SL_WINDOW_FLOOR)
        return "window too small";
    if (win_size - SL_STUB_SIZE > RSMDART_MAX_LEN)
        return "window too long for one map";
    m->iova = NATIVE_TADFU_IOVA;
    m->phys = win_base;
    m->len = win_size - SL_STUB_SIZE;
    return NULL;
}

enum native_act native_step(struct native_kis *n, enum native_ev ev)
{
    if (n->st == NATIVE_WITHDRAWN)
        return NACT_NONE;
    switch (ev) {
    case NEV_BOOT_RECORD:
        if (n->st == NATIVE_OFF)
            n->st = NATIVE_WANTED;
        break;
    case NEV_RECORD:
        n->latched = true;
        n->st = NATIVE_WANTED;
        break;
    case NEV_INHERITED:
        n->latched = true;
        if (n->st == NATIVE_OFF)
            n->st = NATIVE_WANTED;
        break;
    case NEV_READY:
        n->ready = true;
        break;
    case NEV_PUBLISH_OK:
        n->st = NATIVE_PUBLISHED;
        n->publishes++;
        return NACT_NONE;
    case NEV_PUBLISH_FAIL:
        n->st = NATIVE_FAILED;
        n->fails++;
        return NACT_NONE;
    case NEV_HANDOVER:
    case NEV_LAUNCH:
        if (n->st == NATIVE_OFF)
            return NACT_NONE;
        n->st = NATIVE_WITHDRAWN;
        return NACT_WITHDRAW;
    }
    return n->st == NATIVE_WANTED && n->ready ? NACT_PUBLISH : NACT_NONE;
}

enum native_act native_events(struct native_kis *n, u32 mask)
{
    static const enum native_ev order[] = {NEV_INHERITED, NEV_RECORD, NEV_BOOT_RECORD};
    enum native_act act = NACT_NONE;

    for (unsigned i = 0; i < sizeof(order) / sizeof(order[0]); i++) {
        enum native_act a;

        if (!(mask & native_ev_bit(order[i])))
            continue;
        a = native_step(n, order[i]);
        if (a != NACT_NONE)
            act = a;
    }
    return act;
}

enum native_act native_rearm(struct native_kis *n)
{
    if (n->st != NATIVE_WITHDRAWN)
        return NACT_NONE;
    n->st = NATIVE_WANTED;
    return n->ready ? NACT_PUBLISH : NACT_NONE;
}

const char *native_state_name(enum native_state s)
{
    switch (s) {
    case NATIVE_OFF:
        return "off";
    case NATIVE_WANTED:
        return "wanted";
    case NATIVE_PUBLISHED:
        return "published";
    case NATIVE_FAILED:
        return "failed";
    case NATIVE_WITHDRAWN:
        return "withdrawn";
    }
    return "?";
}

const char *native_why_name(enum native_why w)
{
    switch (w) {
    case NWHY_NONE:
        break;
    case NWHY_HANDOVER:
        return "handover";
    case NWHY_LAUNCH:
        return "launch";
    case NWHY_MONITOR:
        return "monitor";
    }
    return "?";
}

const char *native_rc_name(int rc)
{
    switch (rc) {
    case 0:
        return "ok";
    case RSMDART_E_ARG:
        return "bad argument or window";
    case RSMDART_E_RANGE:
        return "iova or length out of range";
    case RSMDART_E_FAULT:
        return "a register access faulted";
    case RSMDART_E_TLB:
        return "TLB command stayed busy";
    case RSMDART_E_READBACK:
        return "TCR/TTBR did not read back";
    case NATIVE_E_LAUNCHING:
        return "main core is launching, publish refused";
    }
    return "?";
}
