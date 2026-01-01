/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* obusbc entry points: argument checks, then the dwc3 and ATC steps in order. A failed step returns at once and leaves state.up
 * as it was. Pure: no library calls. */
#include "obusbc.h"

static int check_args(const struct obusbc_os *os, const struct obusbc_cfg *cfg, const struct obusbc_state *st)
{
    if (!os || !os->rd32 || !os->wr32 || !os->delay_us || !cfg || !st || cfg->ntun > OBUSBC_MAX_TUNABLES || (cfg->ntun && !cfg->tun))
        return OBUSBC_ERR_ARG;
    for (u32 i = 0; i < cfg->ntun; i++) {
        const struct obusbc_tunable *t = &cfg->tun[i];
        if (t->win >= OBUSBC_W_COUNT || t->off >= OBUSBC_WIN_LIMIT || (t->off & 3u) ||
            (t->win == OBUSBC_W_DWC3 && t->off < OBUSBC_DWC3_GLOBAL_BASE))
            return OBUSBC_ERR_ARG;
    }
    return OBUSBC_OK;
}

int obusbc_bringup(const struct obusbc_os *os, const struct obusbc_cfg *cfg, struct obusbc_state *st)
{
    int rc = check_args(os, cfg, st);
    if (rc)
        return rc;
    obusbc_atc_phy_run(os);
    obusbc_dwc3_host_role(os);
    obusbc_dwc3_host_tunables(os);
    rc = obusbc_dwc3_reset(os);
    if (rc)
        return rc;
    obusbc_dwc3_cfg_tunables(os, cfg);
    st->up = 1;
    return OBUSBC_OK;
}

int obusbc_teardown(const struct obusbc_os *os, const struct obusbc_cfg *cfg, struct obusbc_state *st)
{
    int rc = check_args(os, cfg, st);
    if (rc)
        return rc;
    obusbc_atc_susphy_on_and_dummy(os);
    rc = obusbc_dwc3_soft_reset(os);
    if (rc)
        return rc;
    obusbc_atc_reset_assert(os);
    st->up = 0;
    return OBUSBC_OK;
}

int obusbc_replug(const struct obusbc_os *os, const struct obusbc_cfg *cfg, struct obusbc_state *st)
{
    int rc = obusbc_teardown(os, cfg, st);
    if (!rc)
        rc = obusbc_bringup(os, cfg, st);
    if (!rc)
        st->replugs++;
    return rc;
}
