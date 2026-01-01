// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agx_multi.c: see agx_multi.h */
#include "agx_multi.h"

static agx_mu_vfmt_fn g_fmt;

void agx_mu_set_fmt(agx_mu_vfmt_fn f) { g_fmt = f; }

static int mu_snp(char *out, size_t cap, const char *fmt, ...)
{
    va_list ap;
    int n = 0;

    if (cap)
        out[0] = 0;
    if (g_fmt == NULL)
        return 0;
    va_start(ap, fmt);
    n = g_fmt(out, cap, fmt, ap);
    va_end(ap);
    return n;
}

void agx_mu_arg_decode(uint64_t arg, struct agx_mu_arg *o)
{
    o->test = (unsigned)(arg & 0xff);
    o->set_a = (unsigned)((arg >> 8) & 0xff);
    o->set_b = (unsigned)((arg >> 16) & 0xff);
    o->sequential = o->wide = o->reserved = o->recover = 0;
    if (o->test == AGX_MU_A) {
        o->sequential = (int)((arg >> 24) & 1);
        o->wide = (int)((arg >> 25) & 1);
        o->recover = (int)((arg >> 26) & 1);
        if (o->wide) {
            o->set_a = (unsigned)((arg >> 32) & 0xffff);
            o->set_b = (unsigned)((arg >> 48) & 0xffff);
            o->reserved = (arg & 0xffffff00ull & ~0x7000000ull) != 0 || (arg >> 27 & 0x1f) != 0;
        } else {
            o->reserved = (arg >> 27) != 0;
        }
        if (o->sequential && o->recover) /* a sequential run has nothing in flight */
            o->reserved = 1;
    }
    o->e_op = o->e_slot = o->e_ctx = o->e_set = o->e_gap_s = 0;
    o->e_nostage = o->e_adopt = 0;
    if (o->test == AGX_MU_E) {
        const unsigned op = (unsigned)((arg >> 8) & 0xf);
        uint64_t used = 0xffull | 0xfull << 8 | 3ull << 12; /* test, op, slot */

        o->e_op = op;
        o->e_slot = (unsigned)((arg >> 12) & 3);
        o->e_ctx = (unsigned)((arg >> 16) & 0xf);
        o->e_nostage = (int)((arg >> 20) & 1);
        o->e_adopt = (int)((arg >> 21) & 1);
        o->e_gap_s = (unsigned)((arg >> 24) & 0xf);
        o->e_set = (unsigned)((arg >> 32) & 0xffff);
        if (op == AGX_MU_E_SETUP)
            used |= 0xfull << 16 | 1ull << 20 | 0xffffull << 32;
        else if (op == AGX_MU_E_RESTAGE)
            used |= 1ull << 21 | 0xffffull << 32;
        else if (op == AGX_MU_E_RUN)
            used |= 0xfull << 24;
        o->reserved = (arg & ~used) != 0 || o->e_slot > 1 || op < AGX_MU_E_SETUP || op > AGX_MU_E_RUN;
    }
    o->rounds = (unsigned)((arg >> 8) & 0xff);
    o->keep_mem = (int)((arg >> 16) & 1);
    o->kern = (unsigned)(o->test == AGX_MU_C ? (arg >> 24) & 0xff : (arg >> 8) & 0xff);
    o->delay_us = (unsigned)((arg >> 16) & 0xff);
    if (o->rounds == 0)
        o->rounds = AGX_MU_ROUNDS_DEFAULT;
    if (o->rounds > AGX_MU_ROUNDS_MAX)
        o->rounds = AGX_MU_ROUNDS_MAX;
    if (o->kern == 0)
        o->kern = AGX_MU_KERN_DEFAULT;
    if (o->delay_us == 0)
        o->delay_us = 1000;
    else
        o->delay_us *= 100u; /* bits 23:16 count 100 us units: 1..255 -> 100 us .. 25.5 ms */
}

const char *agx_mu_test_name(unsigned t)
{
    return t == AGX_MU_A ? "a" : t == AGX_MU_B ? "b" : t == AGX_MU_C ? "c" : t == AGX_MU_D ? "d" : t == AGX_MU_E ? "e" : "?";
}

int agx_mu_verdict_line(char *out, size_t cap, unsigned test, enum agx_mu_state st, const char *reason)
{
    return mu_snp(out, cap, "agxfw multi %s: %s: %s", agx_mu_test_name(test), st == AGX_MU_PASS ? "PASS" : st == AGX_MU_FAIL ? "FAIL" : "REFUSED", reason ? reason : "");
}

/* append one formatted piece at out + *len (never past cap) */
static void mu_app(char *out, size_t *len, size_t cap, const char *fmt, ...)
{
    va_list ap;
    int n;

    if (g_fmt == NULL || *len + 1 >= cap)
        return;
    va_start(ap, fmt);
    n = g_fmt(out + *len, cap - *len, fmt, ap);
    va_end(ap);
    if (n > 0)
        *len = *len + (size_t)n < cap ? *len + (size_t)n : cap - 1;
}

int agx_mu_bufs_line(char *out, size_t cap, unsigned slot, unsigned ctx, unsigned part, const struct agx_mu_bufrow *rows, unsigned n)
{
    size_t len = 0;

    if (cap == 0)
        return 0;
    out[0] = 0;
    mu_app(out, &len, cap, "agxfw multi: slot %u (ctx %u) buffers [name ctx0-VA user-VA bytes] part %u of 2:", slot, ctx, part);
    for (unsigned i = 0; i < n; i++) {
        char a[24] = "-", b[24] = "-";

        if (rows[i].c0_va)
            (void)mu_snp(a, sizeof a, "0x%llx", (unsigned long long)rows[i].c0_va);
        if (rows[i].u_va)
            (void)mu_snp(b, sizeof b, "0x%llx", (unsigned long long)rows[i].u_va);
        mu_app(out, &len, cap, i ? "; %s %s %s 0x%x" : " %s %s %s 0x%x", rows[i].name, a, b, (unsigned)rows[i].bytes);
    }
    return (int)len;
}

void agx_mu_order_note(struct agx_mu_order *o, unsigned job)
{
    if (o->n < sizeof o->seq)
        o->seq[o->n] = (uint8_t)job;
    o->n++;
}

int agx_mu_order_is_sequential(const struct agx_mu_order *o)
{
    if (o->n == 0 || o->n > sizeof o->seq)
        return 0;
    for (unsigned i = 0; i < o->n; i++)
        if (o->seq[i] != i)
            return 0;
    return 1;
}

int agx_mu_pick_owner(uint32_t slot, const uint32_t *id, unsigned n)
{
    int hit = -1;

    for (unsigned i = 0; i < n; i++)
        if (id[i] == slot) {
            if (hit >= 0)
                return -1;
            hit = (int)i;
        }
    return hit;
}

static int add(char *out, size_t cap, size_t *o, unsigned *n, const char *s)
{
    int w = mu_snp(out + *o, *o < cap ? cap - *o : 0, "%s%s", *n ? ", " : "", s);

    if (w > 0)
        *o += (size_t)w;
    (*n)++;
    return 0;
}

unsigned agx_mu_missing_for_compute(const struct agx_mu_boot *b, char *out, size_t cap)
{
    size_t o = 0;
    unsigned n = 0;

    if (cap)
        out[0] = 0;
    if (!b->gen_layout)
        add(out, cap, &o, &n, "boot bit 64 (generated layout)");
    if (!b->dm_done)
        add(out, cap, &o, &n, "a completed dmring");
    if (!b->perf_tables)
        add(out, cap, &o, &n, "boot bit 256 (per-state tables from the ADT)");
    if (!b->dvfs_caps)
        add(out, cap, &o, &n, "boot bit 2048 (config caps; without them the kern DVFS guard refuses: quantum set by +1024, a cap word < 100)");
    if (!b->dvfs_nolimit)
        add(out, cap, &o, &n, "boot bit 0x100000 (PB model caps = max * 100)");
    if (!b->dvfs_lim1_off)
        add(out, cap, &o, &n, "boot bit 0x400000 (AFR limiter off)");
    if (!b->dvfs_fixcaps)
        add(out, cap, &o, &n, "boot bit 0x800000 (fixed caps = max * 100)");
    if (!b->dvfs_perf_pct)
        add(out, cap, &o, &n, "boot bit 0x10000000 (perf-percent table)");
    if (!b->dvfs_util)
        add(out, cap, &o, &n, "boot bit 0x20000000 (utilisation server)");
    if (!b->kern_built)
        add(out, cap, &o, &n, "the kernel in the image's table (AGX_KTAB_WIN)");
    return n;
}

/* ---- the jobs of a boot ---- */
const char *agx_mu_place_name(int place)
{
    return place == AGX_MU_PLACE_SLOT0 ? "slot 0" : place == AGX_MU_PLACE_SLOT1 ? "slot 1" : place == AGX_MU_PLACE_SINGLE ? "single instance" : "?";
}

void agx_mu_shares(const struct agx_mu_job *prev, const struct agx_mu_job *cur, struct agx_mu_shared *o)
{
    o->same_instance = prev->place == cur->place;
    o->ctx = prev->ctx == cur->ctx;
    o->q_ta = prev->q_ta == cur->q_ta;
    o->q_3d = prev->q_3d == cur->q_3d;
    o->hwbuf = prev->hwbuf == cur->hwbuf;
    o->uma = prev->uma_slot == cur->uma_slot;
    o->arena = o->same_instance || cur->adopted_from == prev->place || prev->adopted_from == cur->place;
    o->registered_before_prev = cur->bound_after < prev->idx;
}

static const char *yn(int v) { return v ? "yes" : "no"; }

static void mu_job_text(char *out, size_t cap, const struct agx_mu_job *j, int with_outcome)
{
    char o[64] = "";

    if (with_outcome)
        (void)mu_snp(o, sizeof o, ", %s, %s", j->done ? "completed" : "did NOT complete", j->partial ? "partial renders" : "plain");
    (void)mu_snp(out, cap, "job %u (%s, ctx %u, queues TA %u 3D %u, HW-buffer ID %u, set %u%s)", j->idx, agx_mu_place_name(j->place), j->ctx, j->q_ta, j->q_3d, j->hwbuf, j->set, o);
}

int agx_mu_share_line(char *out, size_t cap, unsigned part, const struct agx_mu_hist *h, const struct agx_mu_job *cur)
{
    char a[140], b[140];
    struct agx_mu_job c = *cur;
    struct agx_mu_shared sh;
    int n;

    if (cap)
        out[0] = 0;
    c.idx = c.idx ? c.idx : h->kicked + 1;
    mu_job_text(b, sizeof b, &c, 0);
    if (h->last.idx == 0) {
        if (part != 1)
            return 0;
        return mu_snp(out, cap, "agxfw multi share: %s is the first job of this boot: nothing before it", b);
    }
    mu_job_text(a, sizeof a, &h->last, 1);
    agx_mu_shares(&h->last, &c, &sh);
    if (part == 1)
        return mu_snp(out, cap, "agxfw multi share: %s follows %s", b, a);
    {
        char pj[32] = "none";

        if (h->partial_idx)
            (void)mu_snp(pj, sizeof pj, "number %u", h->partial_idx);
        n = mu_snp(out, cap, "agxfw multi share: same context %s, TA queue %s, 3D queue %s, HW-buffer ID %s, instance buffers (kick queues, records, PM, tile heap, channel pages) %s, replay arena %s; "
                             "common to every instance: UMA pool slot %u (%s), stamp page (one word per queue), the DM rings, the PB descriptor page; channels (record 0xf) registered %s the previous job was kicked "
                             "(after %u kick(s), the previous job is number %u); last partial-render job: %s, jobs kicked since then %u, not completed %u",
                   yn(sh.ctx), yn(sh.q_ta), yn(sh.q_3d), yn(sh.hwbuf), yn(sh.same_instance), yn(sh.arena), c.uma_slot, sh.uma ? "same in both" : "differs", sh.registered_before_prev ? "BEFORE" : "AFTER",
                   c.bound_after, h->last.idx, pj, h->since, h->hung_since);
    }
    return n;
}

void agx_mu_hist_kick(struct agx_mu_hist *h, struct agx_mu_job *cur)
{
    cur->idx = ++h->kicked;
    cur->done = 0;
    cur->partial = 0;
    if (h->partial_idx)
        h->since++;
    h->last = *cur;
}

void agx_mu_hist_done(struct agx_mu_hist *h, int done, unsigned partial)
{
    if (h->last.idx == 0)
        return;
    h->last.done = done;
    h->last.partial = partial;
    if (partial) {
        h->partial_idx = h->last.idx;
        h->since = h->hung_since = 0;
    } else if (h->partial_idx && h->last.idx > h->partial_idx && !done)
        h->hung_since++;
}
