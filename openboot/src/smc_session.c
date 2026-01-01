/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* Pure SMC session source and iop-smc-nub window check (see smc_session.h; design.md D 21.2, D 21.4).
 * Shim reason: Windows has no Apple DVFS or SMC driver; exit path: stage 2 (ACPI CPPC with EL2-backed registers), later a
 * native Windows driver. */

#include "smc_session.h"

#define POSTED_ON 1u
#define POSTED_STARTEP 2u
#define POSTED_INIT 4u

static const char *const why_names[] = {"ok", "taken", "afe-off", "afe-fail", "afe-busy",
                                        "region", "mbox", "send", "timeout", "window"};

const char *smc_sess_why_str(u8 why)
{
    if (why < sizeof(why_names) / sizeof(why_names[0]))
        return why_names[why];
    return "?";
}

bool smc_window_ok(u64 pa, u32 len, u64 rbase, u64 rsize)
{
    if (pa == 0 || len == 0 || rsize == 0)
        return false;
    if (pa + len < pa || rbase + rsize < rbase)
        return false;
    if (pa < rbase || pa + len > rbase + rsize)
        return false;
    if ((pa & (SMC_SESS_PAGE - 1)) + (u64)len > SMC_SESS_PAGE)
        return false;
    return true;
}

static enum smc_sess_st sess_end(struct smc_session *s, u8 st, u8 why)
{
    s->st = st;
    s->why = why;
    return (enum smc_sess_st)st;
}

enum smc_sess_st smc_sess_begin(struct smc_session *s, struct smc_mbox_xport *mx, const struct smc_afe_snap *afe,
                                u64 rg_base, u64 rg_size, bool allow_own, u64 init_word)
{
    if (!s)
        return SMC_SESS_ST_FAIL;
    *s = (struct smc_session){0};
    s->mx = mx;
    s->init_word = init_word;
    s->rg_base = rg_base;
    s->rg_size = rg_size;
    if (!afe)
        return sess_end(s, SMC_SESS_ST_FAIL, SMC_SESS_TAKEN);
    if (!mx || !mx->io)
        return sess_end(s, SMC_SESS_ST_FAIL, SMC_SESS_MBOX);
    /* The region is checked before the AFE state: the identity-map coverage and the AFE evidence are for this range only
     * (D 21.4). */
    if (rg_base != SMC_SESS_REGION_PA_T6050 || rg_size != SMC_SESS_REGION_SZ_T6050)
        return sess_end(s, SMC_SESS_ST_FAIL, SMC_SESS_REGION);
    switch (afe->state) {
    case SMC_AFE_DONE:
        /* SS-1: adopt; the AFE's last request is answered at DONE, so IDs from next_id & 15 on are free (D 21.1 F-S3). */
        s->win = afe->win;
        if (!smc_window_ok(s->win, SMC_SESS_WIN_CHECK_LEN, rg_base, rg_size))
            return sess_end(s, SMC_SESS_ST_FAIL, SMC_SESS_WINDOW);
        s->src = SMC_SESS_SRC_AFE;
        s->first_id = afe->next_id & 15;
        return sess_end(s, SMC_SESS_ST_OK, SMC_SESS_OK);
    case SMC_AFE_FAIL:
        return sess_end(s, SMC_SESS_ST_FAIL, SMC_SESS_AFE_FAIL); /* SS-3 */
    case SMC_AFE_OFF:
        if (!allow_own)
            return sess_end(s, SMC_SESS_ST_FAIL, SMC_SESS_AFE_OFF);
        /* SS-2: the AFE never started; run its recipe, one attempt. */
        s->src = SMC_SESS_SRC_OWN;
        s->phase = SMC_SESS_PH_ON;
        s->t_begin_us = mx->io->now_us(mx->io->ctx);
        return sess_end(s, SMC_SESS_ST_PENDING, SMC_SESS_OK);
    default:
        return sess_end(s, SMC_SESS_ST_FAIL, SMC_SESS_AFE_BUSY); /* SS-3: BUSY or an unknown state value */
    }
}

/* The WIN phase: the only phase that reads the mailbox (the AFE path reads I2A only from AF_WIN, ui_mtp_probe.c@22d7368:1278).
 * At most SMC_MBOX_SKIP_MAX + 1 pops per step; other endpoints are counted and dropped unanswered (D 21.3 item 3). */
static enum smc_sess_st sess_win(struct smc_session *s)
{
    for (u32 i = 0; i < SMC_MBOX_SKIP_MAX + 1; i++) {
        u8 ep = 0;
        u64 m = 0;
        int r = smc_mbox_pop(s->mx, &ep, &m);
        if (r < 0)
            return sess_end(s, SMC_SESS_ST_FAIL, SMC_SESS_MBOX);
        if (r == 0)
            break;
        if (ep != SMC_MBOX_EP_SMC) {
            s->dropped++;
            continue;
        }
        s->win = m;
        if (!smc_window_ok(m, SMC_SESS_WIN_CHECK_LEN, s->rg_base, s->rg_size))
            return sess_end(s, SMC_SESS_ST_FAIL, SMC_SESS_WINDOW);
        s->first_id = 1; /* INITIALIZE used ID 0 (D 21.3 item 4) */
        return sess_end(s, SMC_SESS_ST_OK, SMC_SESS_OK);
    }
    return SMC_SESS_ST_PENDING;
}

enum smc_sess_st smc_sess_step(struct smc_session *s)
{
    if (!s)
        return SMC_SESS_ST_FAIL;
    if (s->st != SMC_SESS_ST_PENDING)
        return (enum smc_sess_st)s->st;
    /* a zeroed session that never went through smc_sess_begin is PENDING with no transport: end it, touch nothing */
    if (s->phase == SMC_SESS_PH_NONE || !s->mx || !s->mx->io)
        return sess_end(s, SMC_SESS_ST_FAIL, SMC_SESS_MBOX);
    u64 now = s->mx->io->now_us(s->mx->io->ctx);

    if (s->phase == SMC_SESS_PH_ON) {
        if (now - s->t_begin_us > SMC_SESS_T_WINDOW_US)
            return sess_end(s, SMC_SESS_ST_FAIL, SMC_SESS_SEND);
        if (!(s->posted & POSTED_ON) && smc_mbox_post(s->mx, SMC_MBOX_EP_MGMT, SMC_SESS_W_AP_PWR_ON)) {
            s->posted |= POSTED_ON;
            s->t_on_us = now;
            s->phase = SMC_SESS_PH_STARTEP;
        }
        return SMC_SESS_ST_PENDING;
    }

    /* STARTEP, INIT, WIN: the 3 s bound runs from the AP_PWR_STATE ON post (ui_mtp_probe.c@22d7368:1262). */
    if (now - s->t_on_us > SMC_SESS_T_WINDOW_US)
        return sess_end(s, SMC_SESS_ST_FAIL, s->phase == SMC_SESS_PH_WIN ? SMC_SESS_TIMEOUT : SMC_SESS_SEND);

    switch (s->phase) {
    case SMC_SESS_PH_STARTEP:
        if (now - s->t_on_us >= SMC_SESS_T_STARTEP_US && !(s->posted & POSTED_STARTEP) &&
            smc_mbox_post(s->mx, SMC_MBOX_EP_MGMT, SMC_SESS_W_START_EP20)) {
            s->posted |= POSTED_STARTEP;
            s->phase = SMC_SESS_PH_INIT;
        }
        return SMC_SESS_ST_PENDING;
    case SMC_SESS_PH_INIT:
        if (now - s->t_on_us >= SMC_SESS_T_INIT_US && !(s->posted & POSTED_INIT) &&
            smc_mbox_post(s->mx, SMC_MBOX_EP_SMC, smc_with_id(s->init_word, 0))) {
            s->posted |= POSTED_INIT;
            s->phase = SMC_SESS_PH_WIN;
        }
        return SMC_SESS_ST_PENDING;
    case SMC_SESS_PH_WIN:
        return sess_win(s);
    default:
        return sess_end(s, SMC_SESS_ST_FAIL, SMC_SESS_SEND); /* not reachable: begin sets PH_ON for every PENDING session */
    }
}
