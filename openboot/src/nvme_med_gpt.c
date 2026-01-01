/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

#include "nvme_med_gpt.h"
#include "string.h"

#define IDLE_US 5000000ull
#define STEPS 6u
#define BLK 4096u

enum { ST_IDLE, ST_OPEN, ST_COMMITTING };

static void say(char *why, u32 cap, const char *s)
{
    u32 i = 0;
    for (; cap && i + 1 < cap && s[i]; i++)
        why[i] = s[i];
    if (cap)
        why[i] = 0;
}

static enum med_gpt_wr refused(struct med_gpt *g, char *why, u32 cap, const char *reason)
{
    say(why, cap, reason);
    g->st.refused++;
    return MGW_REFUSED;
}

static void close_tx(struct med_gpt *g)
{
    memcpy(&g->stage, &g->ref, sizeof(g->stage));
    g->state = ST_IDLE;
}

void med_gpt_init(struct med_gpt *g, const struct gpt_raw *ref, struct gpt_win w)
{
    memset(g, 0, sizeof(*g));
    memcpy(&g->ref, ref, sizeof(g->ref));
    memcpy(&g->stage, ref, sizeof(g->stage));
    g->w = w;
}

enum med_gpt_wr med_gpt_write(struct med_gpt *g, u64 lba, u32 n, const u8 *data, u64 now_us, char *why, u32 cap)
{
    if (cap)
        why[0] = 0;
    for (u32 i = 0; i < n; i++) {
        if (gpt_raw_index(&g->ref, lba + i) < 0)
            return refused(g, why, cap, "mixed");
    }
    if (g->st.latched_off)
        return refused(g, why, cap, "latched");
    if (g->state == ST_COMMITTING)
        return refused(g, why, cap, "busy");
    for (u32 i = 0; i < n; i++)
        memcpy(g->stage.blk[gpt_raw_index(&g->ref, lba + i)], data + (u64)i * BLK, BLK);
    g->state = ST_OPEN;
    g->last_us = now_us;
    if (!gpt_set_sealed(&g->stage)) {
        g->st.staged++;
        return MGW_STAGED;
    }
    switch (gpt_policy_check(&g->ref, &g->stage, g->w, why, cap)) {
    case GPV_NOOP:
        close_tx(g);
        g->st.noops++;
        return MGW_NOOP;
    case GPV_ALLOW:
        g->state = ST_COMMITTING;
        g->step = 0;
        return MGW_COMMIT;
    default:
        close_tx(g);
        g->st.refused++;
        return MGW_REFUSED;
    }
}

bool med_gpt_read(const struct med_gpt *g, u64 lba, u8 *out4k)
{
    int i = gpt_raw_index(&g->ref, lba);
    if (g->state == ST_IDLE || i < 0)
        return false;
    memcpy(out4k, g->stage.blk[i], BLK);
    return true;
}

void med_gpt_flush(struct med_gpt *g)
{
    if (g->state != ST_OPEN)
        return;
    close_tx(g);
    g->st.reverts_flush++;
}

void med_gpt_tick(struct med_gpt *g, u64 now_us)
{
    if (g->state != ST_OPEN || (now_us >= g->last_us && now_us - g->last_us < IDLE_US))
        return;
    close_tx(g);
    g->st.reverts_timeout++;
}

bool med_gpt_commit_next(struct med_gpt *g, struct med_gpt_step *s)
{
    const struct gpt_raw *t = &g->stage;
    if (g->state != ST_COMMITTING)
        return false;
    memset(s, 0, sizeof(*s));
    switch (g->step) {
    case 0:
        *s = (struct med_gpt_step){.lba = t->bak_arr_lba, .n = 4, .src = t->blk[6]};
        break;
    case 1:
        *s = (struct med_gpt_step){.lba = t->bak_hdr_lba, .n = 1, .src = t->blk[10]};
        break;
    case 3:
        *s = (struct med_gpt_step){.lba = 1, .n = 5, .src = t->blk[1]};
        break;
    case 5:
        *s = (struct med_gpt_step){.lba = 1, .n = 5, .src = t->blk[1], .verify = true};
        break;
    default:
        s->flush = true;
    }
    return true;
}

void med_gpt_commit_done(struct med_gpt *g, bool ok)
{
    if (g->state != ST_COMMITTING)
        return;
    if (!ok) {
        g->st.latched_off = true;
        g->st.hw_err++;
        close_tx(g);
        return;
    }
    if (++g->step < STEPS)
        return;
    memcpy(&g->ref, &g->stage, sizeof(g->ref));
    g->st.commits++;
    g->state = ST_IDLE;
}

const struct med_gpt_stats *med_gpt_stats(const struct med_gpt *g)
{
    return &g->st;
}
