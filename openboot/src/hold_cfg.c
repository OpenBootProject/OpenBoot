/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

#include "hold_cfg.h"
#include "hold_decide.h"

struct hold_cfg hold_cfg_resolve(const struct ob_settings *s, u8 def_mode, bool def_arm, u32 def_win_ms, bool def_poll)
{
    struct hold_cfg c = {.mode = def_mode > 2 ? 0 : def_mode,
                         .arm = def_arm,
                         .poll = def_poll,
                         .win_ms = def_win_ms >= 500 && def_win_ms <= 60000 ? def_win_ms : HOLD_CONNECT_MS,
                         .src = 0};

    if (!s || s->store != OBST_OK || s->state[OBV_HOLD] != OBVS_OK || !s->hold_have)
        return c;
    if ((s->hold_have & OBH_MODE) && s->hold_mode <= 2)
        c.mode = s->hold_mode;
    if (s->hold_have & OBH_ARM)
        c.arm = s->hold_arm != 0;
    if ((s->hold_have & OBH_WIN) && s->hold_win_ms >= 500 && s->hold_win_ms <= 60000)
        c.win_ms = s->hold_win_ms;
    if (s->hold_have & OBH_POLL)
        c.poll = s->hold_poll != 0;
    c.src = 1;
    return c;
}
