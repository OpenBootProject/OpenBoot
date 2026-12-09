/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
#include "obatc_state.h"

void obatc_state_init(struct obatc_state *s)
{
    s->mode = 0;
    s->acio_on = 0;
}

int obatc_state_open(struct obatc_state *s, int mode)
{
    if (mode != 1 && mode != 2)
        return OBATC_ST_INVAL;
    if (s->mode == mode)
        return OBATC_ST_OK;
    if (s->mode != 0 || s->acio_on)
        return OBATC_ST_BUSY;
    s->mode = mode;
    return OBATC_ST_OK;
}

int obatc_state_close(struct obatc_state *s)
{
    if (s->mode == 0)
        return OBATC_ST_OK;
    if (s->acio_on)
        return OBATC_ST_BUSY;
    s->mode = 0;
    return OBATC_ST_OK;
}

int obatc_state_acio(struct obatc_state *s, int on)
{
    if (on && s->mode != 2)
        return OBATC_ST_BUSY;
    s->acio_on = on ? 1 : 0;
    return OBATC_ST_OK;
}
