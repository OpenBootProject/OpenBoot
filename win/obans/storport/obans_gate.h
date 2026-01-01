/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* obans glue decisions that need no Storport: when the poll timer runs and how long, and which aborted tags wait for the quiet point.
 * A reset orphans the hardware commands in flight, and nothing in the guest's reach stops them (the mediator keeps them until the coprocessor reaps them; CC.EN 0
 * only ends the virtual controller). The reset completes the SRBs itself (Storport owns them from then on and the glue never touches them again), except those
 * of aborted READs that target the SRB's own pages: the orphan may still write into them, so those SRBs are held with their tag. The tags, and the bounce buffer of a
 * bounced command, are held until the mediator reports no orphan (VANS_ORPHAN_MASK 0) or CAP.TO after the reset, the time the hardware needs to finish or fail any command, whichever comes first. The same point releases the bounce buffer.
 * Plain C, no globals; the glue calls these under its lock. The including file defines OB_BARRIER(), a full memory barrier. */
#ifndef OBANS_GATE_H
#define OBANS_GATE_H

#include "obans.h"

#ifndef OB_BARRIER
#error "define OB_BARRIER() before including obans_gate.h"
#endif

/* in_core counts the entry points inside the core. The including file may define OB_INC / OB_DEC as atomic operations (a glue whose StartIo enters with no
 * lock, on several processors at once, and can be interrupted by its own interrupt routine); the default is plain C. */
#ifndef OB_INC
#define OB_INC(p) (++*(p))
#define OB_DEC(p) (--*(p))
#endif

#define OB_POLL_US 1000u  /* the fast tick: one CSTS read (an EL2 exit, the mediator's completion walk) per millisecond; while a reset holds tags, and while the interrupt is not arriving */
#define OB_WDOG_US 100000u /* the watchdog tick while a tag is in flight and the interrupt works: it only recovers a lost interrupt */

/* The glue's microsecond clock. A failed or backwards counter read still advances it by one step, so every deadline is reached and the clock never goes back. */
struct ob_clock {
    u64 last_us;
    u32 fails; /* reads that did not yield a usable value */
};

static inline u64 ob_clock_us(struct ob_clock *c, bool qpc_ok, u64 qpc_us, u32 step_us)
{
    if (qpc_ok && qpc_us >= c->last_us)
        c->last_us = qpc_us;
    else {
        c->last_us += step_us;
        c->fails++;
    }
    return c->last_us;
}

/* A wait loop stops after this many iterations whatever the clock says (each iteration stalls step_us; +2 covers the partial first and last). */
static inline u32 ob_wait_max_iters(u32 wait_us, u32 step_us)
{
    return wait_us / step_us + 2;
}

struct ob_gate {
    volatile long resetting; /* a reset runs: StartIo answers BUSY, the ISR and the timer leave the core alone */
    volatile long in_core;   /* the entry points inside the core, counted; a reset waits for 0 after setting resetting */
    u32 armed;               /* a timer call is pending */
    u32 finds;               /* ticks that found completions the interrupt had not delivered: a lost interrupt, or (rarely) one still in flight */
    volatile long irq_seen;  /* the ISR claimed an interrupt since the last tick */
    u32 fast;                /* the last tick found work and no interrupt had come: the interrupt does not arrive, poll every OB_POLL_US */
    u64 held[OBANS_MASK_WORDS]; /* tags a reset aborted: the tag (and the bounce buffer) stay until their quiet point; the SRB is already completed */
    u64 at_us[OBANS_MAX_TAGS]; /* of a held tag: its quiet point on the monotonic clock the glue reads (now_us), fixed by the reset that aborted it */
};

/* An entry point of the core: counted in, refused while a reset runs. The reset side sets resetting, then waits for in_core 0. Both sides put a full barrier
 * between their store and their load (Dekker). */
static inline bool ob_gate_enter(struct ob_gate *g)
{
    OB_INC(&g->in_core);
    OB_BARRIER();
    if (!g->resetting)
        return true;
    OB_DEC(&g->in_core);
    return false;
}

static inline void ob_gate_leave(struct ob_gate *g)
{
    OB_BARRIER();
    OB_DEC(&g->in_core);
}

/* the ISR claimed an interrupt */
static inline void ob_gate_irq(struct ob_gate *g)
{
    g->irq_seen = 1;
}

/* A tick polled the core and found (or not) completions. Work found with no interrupt since the previous tick means the interrupt is not arriving: count it and
 * poll every OB_POLL_US until an interrupt is seen again. A tick that finds nothing counts nothing. */
static inline void ob_gate_tick(struct ob_gate *g, bool found)
{
    if (found)
        g->finds++;
    g->fast = found ? !g->irq_seen : g->fast && !g->irq_seen;
    g->irq_seen = 0;
}

/* the next timer interval in us, 0: none. The watchdog period while a tag is live (OB_POLL_US once the interrupt proved not to arrive), whatever deadline is pending:
 * the poll never waits for a quiet point. With no live tag but a held one the tick runs every OB_POLL_US, and the last call lands on the nearest deadline, never after it. */
static inline bool ob_mask_any(const u64 *m)
{
    u64 o = 0;
    for (u32 w = 0; w < OBANS_MASK_WORDS; w++)
        o |= m[w];
    return o != 0;
}

static inline u32 ob_gate_next_us(const struct ob_gate *g, bool live, u64 now_us)
{
    u32 n = ob_mask_any(g->held) || (live && g->fast) ? OB_POLL_US : live ? OB_WDOG_US : 0;
    for (u32 t = 0; t < OBANS_MAX_TAGS; t++) {
        if (OBANS_M_TEST(g->held, t)) {
            u64 left = g->at_us[t] > now_us ? g->at_us[t] - now_us : 1;
            if (left < n)
                n = (u32)left;
        }
    }
    return n;
}

/* The aborted tags whose SRB the reset must keep: a READ with no bounce buffer was given the SRB's own pages, and its orphan may still write there. Completing that SRB
 * hands the pages back to Windows, so it waits for the quiet point. A bounced READ writes the driver's buffer, a WRITE or a FLUSH writes nothing: those SRBs complete at once. */
static inline void ob_gate_hold_srbs(const struct obans *a, const u64 *aborted, u64 *out)
{
    for (u32 w = 0; w < OBANS_MASK_WORDS; w++)
        out[w] = 0;
    for (u32 t = 0; t < OBANS_MAX_TAGS; t++)
        if (OBANS_M_TEST(aborted, t) && a->t[t].data_in && !a->t[t].bounced)
            OBANS_M_SET(out, t);
}

/* the reset hands the SRB of every aborted tag to bus_reset (the glue completes it) and forgets it, so no later completion, copy-back or status write can reach an SRB
 * Windows owns again; srb[t] of a tag that is not live is NULL */
static inline void ob_gate_drop_srbs(void *srb[OBANS_MAX_TAGS], const u64 *aborted, void (*bus_reset)(void *ctx, void *srb), void *ctx)
{
    for (u32 t = 0; t < OBANS_MAX_TAGS; t++) {
        void *s = srb[t];
        if (OBANS_M_TEST(aborted, t) && s) {
            srb[t] = NULL;
            bus_reset(ctx, s);
        }
    }
}

/* the tags whose SRB Windows still waits for and that no reset holds back: what a crashed coprocessor leaves behind (the glue completes them with an error through
 * ob_gate_drop_srbs; a held tag completes at its quiet point) */
static inline void ob_gate_live_srbs(void *const srb[OBANS_MAX_TAGS], const u64 *held, u64 *out)
{
    for (u32 w = 0; w < OBANS_MASK_WORDS; w++)
        out[w] = 0;
    for (u32 t = 0; t < OBANS_MAX_TAGS; t++)
        if (srb[t] && !OBANS_M_TEST(held, t))
            OBANS_M_SET(out, t);
}

/* a reset finished (or failed): its newly aborted tags are held, each until now + to_us. A tag already held keeps its first deadline: a repeated reset
 * (Storport timing the held requests out again) cannot postpone it, and the tags it orphans anew wait their own to_us. */
static inline void ob_gate_reset_done(struct ob_gate *g, const u64 *aborted, u64 now_us, u32 to_us)
{
    for (u32 t = 0; t < OBANS_MAX_TAGS; t++)
        if (OBANS_M_TEST(aborted, t) && !OBANS_M_TEST(g->held, t))
            g->at_us[t] = now_us + (to_us ? to_us : 1);
    for (u32 w = 0; w < OBANS_MASK_WORDS; w++)
        g->held[w] |= aborted[w];
}

/* A held tag is quiet when the mediator reports no orphaned hardware command (orphan_mask 0: every command of the reset has been reaped), or CAP.TO has
 * elapsed since the reset, whichever comes first: the mask ends the wait early, CAP.TO stays the fallback for an ANS that never answers. */
static inline bool ob_gate_tag_due(const struct ob_gate *g, u32 t, u32 orphan_mask, u64 now_us)
{
    return OBANS_M_TEST(g->held, t) && (orphan_mask == 0 || now_us >= g->at_us[t]);
}

static inline bool ob_gate_quiet_due(const struct ob_gate *g, u32 orphan_mask, u64 now_us)
{
    for (u32 t = 0; t < OBANS_MAX_TAGS; t++)
        if (ob_gate_tag_due(g, t, orphan_mask, now_us))
            return true;
    return false;
}

/* the held tags whose quiet point has come, once (they leave the held set) */
static inline bool ob_gate_take_due(struct ob_gate *g, u32 orphan_mask, u64 now_us, u64 *due)
{
    for (u32 w = 0; w < OBANS_MASK_WORDS; w++)
        due[w] = 0;
    for (u32 t = 0; t < OBANS_MAX_TAGS; t++)
        if (ob_gate_tag_due(g, t, orphan_mask, now_us))
            OBANS_M_SET(due, t);
    for (u32 w = 0; w < OBANS_MASK_WORDS; w++)
        g->held[w] &= ~due[w];
    return ob_mask_any(due);
}

/* The quiet point: the due tags are completed first (collect), the bounce buffer is released after. Completing an aborted tag that owned the bounce buffer
 * puts it in quarantine (obans_complete), so a release before the completion would be undone by it. */
static inline void ob_gate_quiet_point(struct ob_gate *g, struct obans *a, u32 orphan_mask, u64 now_us, void (*collect)(void *ctx, const u64 *tags), void *ctx)
{
    u64 due[OBANS_MASK_WORDS];
    if (!ob_gate_take_due(g, orphan_mask, now_us, due))
        return;
    collect(ctx, due);
    obans_bounce_release(a);
}

#endif
