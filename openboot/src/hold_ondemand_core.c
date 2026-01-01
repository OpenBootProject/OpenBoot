/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

#include "hold_ondemand_core.h"

void od_init(struct od *o, const struct od_boot *b)
{
    *o = (struct od){.st = OD_OFF, .nev = -1};
    if (b->verdict != HOLD_DARK)
        o->why = OD_WHY_NOT_DARK;
    else if (!b->core_reclaimable)
        o->why = OD_WHY_NO_CORE;
    else if (!b->hpm_open)
        o->why = OD_WHY_NO_HPM;
    else
        o->st = OD_WAIT;
}

bool od_record(struct od *o, enum hpm_vdm_ev ev, const char *tag, bool plug)
{
    int nev;

    if (o->st == OD_OFF || !hpm_vdm_tag_is_debugusb(tag))
        return false;
    if (ev == HPM_VDM_NONE || (ev == HPM_VDM_BASELINE && !plug))
        return false; /* an unchanged reading is no event; a record that was there at the first look, with no plug, is the stale kind hold_decide ignores too */
    if (o->st != OD_WAIT) {
        o->later++;
        return false;
    }
    nev = hpm_vdm_native_event(ev, tag);
    if (nev < 0)
        return false;
    o->seen++;
    o->nev = nev;
    o->st = OD_REQUESTED;
    return true;
}

enum od_act od_service(struct od *o, const struct od_env *env)
{
    if (o->st != OD_REQUESTED || o->starting)
        return OD_ACT_NONE;
    if (!env->core_reclaimable) {
        o->st = OD_FAILED;
        o->why = OD_WHY_STARTED;
        return OD_ACT_NONE;
    }
    o->starting = true;
    o->starts++;
    return OD_ACT_START;
}

void od_started(struct od *o, bool ok)
{
    if (o->st != OD_REQUESTED || !o->starting)
        return;
    o->starting = false;
    o->st = ok ? OD_UP : OD_FAILED;
    o->why = ok ? OD_WHY_NONE : OD_WHY_START_FAIL;
}

const char *od_state_name(enum od_state s)
{
    switch (s) {
        case OD_OFF:
            return "off";
        case OD_WAIT:
            return "wait";
        case OD_REQUESTED:
            return "requested";
        case OD_UP:
            return "up";
        case OD_FAILED:
            return "failed";
    }
    return "?";
}

const char *od_why_name(enum od_why w)
{
    switch (w) {
        case OD_WHY_NONE:
            return "";
        case OD_WHY_NOT_DARK:
            return "the boot's hold verdict is not dark";
        case OD_WHY_NO_CORE:
            return "no debug core to start";
        case OD_WHY_NO_HPM:
            return "hpm0 is not read";
        case OD_WHY_STARTED:
            return "the core was started already (a launch began)";
        case OD_WHY_START_FAIL:
            return "the debug core did not start";
    }
    return "?";
}
