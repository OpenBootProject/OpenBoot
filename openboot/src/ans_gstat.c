/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* See ans_gstat.h. */

#include "ans_gstat.h"
#include "lifeline.h"

#ifdef DBG_HOST
#include <stdio.h>
#include <string.h>
#else
#include "string.h"
#include "utils.h"
#endif

/* the words this file knows by number (include/ans_native.h) */
enum { W_START = 0, W_CRASH = 4, W_STOP = 5, W_ISR = 8, W_DPC = 9, W_SUBMIT = 10, W_TICK = 11, W_BUSY = 15, W_WRITES = 16, W_HW = 18, W_CAPHIT = 19, W_TCBFAIL = 20, W_LATRD = 30 };
#define AT_ONCE (1u << W_TICK | 1u << W_BUSY | 1u << W_HW | 1u << W_CAPHIT | 1u << W_TCBFAIL)

static struct ans_gstat g_stat;
static char g_line[ANS_GSTAT_LINE];
static u32 g_taken;
static u64 g_word_at; /* when the driver wrote its last word, 0: never */

/* what snprintf left in a buffer of `max` bytes */
static int fits(int n, u32 max)
{
    return n <= 0 || !max ? 0 : (u32)n < max ? n : (int)max - 1;
}

static int as_it_is(u32 slot, u32 val, char *out, u32 max)
{
    return fits(snprintf(out, max, "ans-native: gstat %u 0x%x\n", slot, val), max);
}

static int counts(const struct ans_gstat *g, const char *what, char *out, u32 max)
{
    u32 n, room = max - 1; /* one byte stays for the newline */

    if (max < 2)
        return 0;
    n = fits(snprintf(out, room, "ans-native: gstat %s", what), room);
    for (u32 i = ANSN_GSTAT_CNT; i < ANSN_GSTAT_CRASH_SLOT; i++)
        if (g->have >> i & 1)
            n += fits(snprintf(out + n, room - n, " %u=0x%x", i, g->v[i]), room - n);
    if (g->hb)
        n += fits(snprintf(out + n, room - n, " heartbeat=0x%x", g->hb), room - n);
    out[n++] = '\n';
    out[n] = 0;
    return (int)n;
}

int ans_gstat_sum(struct ans_gstat *g, u32 slot, u64 now, u64 freq, char *out, u32 max)
{
    bool end = slot == W_CRASH || slot == W_STOP;

    if (!g->run || !g->news || !(end || (now >= g->sum_at && slot <= g->last)))
        return 0;
    g->news = false;
    g->sum_at = now + ANS_GSTAT_EVERY_S * freq;
    return counts(g, "sum", out, max);
}

/* word 15 with bit 31: 15..8 commands in flight, 7..0 the head of the IO completion queue. The driver writes one every 16 ticks (160 ms) with a command in flight.
 * A head that has not moved twice in a row, less than a second apart, means that nothing completed. */
static int heartbeat(struct ans_gstat *g, u32 val, u64 now, u64 freq, char *out, u32 max)
{
    bool same = g->hb && ((val ^ g->hb) & 0xff) == 0 && now - g->hb_at < freq && (val >> 8 & 0xff);

    g->hb = val;
    g->hb_at = now;
    if (!same) {
        g->hb_since = now;
        g->hb_same = 0;
        return 0;
    }
    if (++g->hb_same < 2 || (g->hb_said && now - g->hb_said < freq))
        return 0;
    g->hb_said = now;
    return fits(snprintf(out, max, "ans-native: gstat %u 0x%x: %u in flight, the queue's head has not moved for %u ms\n", W_BUSY, val, val >> 8 & 0xff,
                         (u32)((now - g->hb_since) * 1000 / freq)), max);
}

/* The READ time of the round that this word ends, for each READ. READs: the completions found by anybody less the WRITEs sent; the driver tells its counts only
 * when nothing is in flight, so both are complete. The sum comes in 1/8 ticks and wraps. */
static int slow_reads(struct ans_gstat *g, u64 now, u64 freq, char *out, u32 max)
{
    u32 done = g->v[W_ISR] + g->v[W_DPC] + g->v[W_SUBMIT] + g->v[W_TICK];
    u32 n = done - g->done - (g->v[W_WRITES] - g->writes);
    u64 us = (u64)(u32)(g->v[W_LATRD] - g->lat) * 8 * 1000000 / freq;
    bool base = g->base;

    g->done = done;
    g->writes = g->v[W_WRITES];
    g->lat = g->v[W_LATRD];
    g->base = true;
    if (!base)
        return 0;
    if (n == 0 || n >> 31)
        n = 1;
    us /= n;
    if (us < ANS_GSTAT_SLOW_US || (g->slow_said && now - g->slow_said < freq))
        return 0;
    g->slow_said = now;
    return fits(snprintf(out, max, "ans-native: slow: %u READs took %lu us each\n", n, us), max);
}

/* is this count to be said now? */
static bool due(struct ans_gstat *g, u32 i, u64 now, u64 freq)
{
    if (!(g->owed >> i & 1) || ((g->said >> i & 1) && now - g->at[i] < freq))
        return false;
    g->owed &= ~(1u << i);
    g->said |= 1u << i;
    g->at[i] = now;
    return true;
}

int ans_gstat_word(struct ans_gstat *g, u32 slot, u32 val, u64 now, u64 freq, char *out, u32 max)
{
    int n;

    if (slot >= ANSN_GSTAT_SLOTS)
        return 0;
    if (!g->run || slot < ANSN_GSTAT_CNT || slot == ANSN_GSTAT_CRASH_SLOT) {
        if (slot == W_START && val == 0 && freq) {
            memset(g, 0, sizeof(*g));
            g->run = true;
            g->sum_at = now + ANS_GSTAT_FIRST_S * freq;
        } else if (slot == W_START || slot == W_CRASH || slot == W_STOP || slot == ANSN_GSTAT_CRASH_SLOT) {
            g->run = false;
        }
        return as_it_is(slot, val, out, max);
    }
    g->last = slot;
    if (slot == W_BUSY && val >> 31)
        return heartbeat(g, val, now, freq, out, max);
    if ((AT_ONCE >> slot & 1) && val != g->v[slot])
        g->owed |= 1u << slot;
    g->v[slot] = val;
    g->have |= 1u << slot;
    g->news = true;
    if (due(g, slot, now, freq))
        return as_it_is(slot, val, out, max);
    if (slot == W_LATRD && (n = slow_reads(g, now, freq, out, max)) > 0)
        return n;
    for (u32 i = ANSN_GSTAT_CNT; g->owed && i < ANSN_GSTAT_CRASH_SLOT; i++)
        if (due(g, i, now, freq))
            return as_it_is(i, g->v[i], out, max);
    return 0;
}

void ans_gstat_log(u32 slot, u32 val, u64 now, u64 freq)
{
    int n;

    g_word_at = now;
    if (__atomic_exchange_n(&g_taken, 1, __ATOMIC_ACQUIRE)) { /* another processor is in here: nobody waits, the word is written as it is */
        char line[64];

        n = as_it_is(slot, val, line, sizeof(line));
        if (n > 0)
            lifeline_log_write(line, (size_t)n);
        return;
    }
    n = ans_gstat_sum(&g_stat, slot, now, freq, g_line, sizeof(g_line));
    if (n > 0)
        lifeline_log_write(g_line, (size_t)n);
    n = ans_gstat_word(&g_stat, slot, val, now, freq, g_line, sizeof(g_line));
    if (n > 0)
        lifeline_log_write(g_line, (size_t)n);
    __atomic_store_n(&g_taken, 0, __ATOMIC_RELEASE);
}

int ans_gstat_now(u64 now, u64 freq, char *out, u32 max)
{
    u64 at = g_word_at; /* all of this is read without the mark: counts only, a torn set harms nobody */
    char what[80];

    if (!at || !freq)
        snprintf(what, sizeof(what), "now, no word yet");
    else
        snprintf(what, sizeof(what), "now%s, last word %lu ms ago:", g_stat.run ? "" : " (no driver runs)", now > at ? (now - at) * 1000 / freq : 0);
    return counts(&g_stat, what, out, max);
}
