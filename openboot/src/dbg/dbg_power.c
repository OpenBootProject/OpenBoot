/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* See dbg_power.h. Read-only by construction: the only access is dbg_mem_read of the two pages. */
#include "dbg/dbg_power.h"
#include "cpuperf_guard.h"
#include "dbg/dbg_cpuperf.h"
#include "dbg/dbg_guard.h"
#include "dbg/dbg_hw.h"
#include "dbg/dbg_util.h"
#include <stdarg.h>

#define RETRY 8u

struct out {
    char *buf;
    size_t cap, len;
};

static void __attribute__((format(printf, 2, 3))) add(struct out *o, const char *fmt, ...)
{
    va_list ap;
    size_t left = o->cap - o->len;
    int n;

    if (left <= 1)
        return;
    va_start(ap, fmt);
    n = dbg_vsnprintf(o->buf + o->len, (u32)left, fmt, ap);
    va_end(ap);
    o->len += (size_t)n < left ? (size_t)n : left - 1;
}

struct view {
    const struct smct_page *p;
    u64 now_ms;
    u32 mask; /* 0 for a stale page */
};

static bool has(const struct view *v, u32 ch)
{
    return (v->mask >> ch) & 1u;
}

static void num(struct out *o, const struct view *v, const char *name, u32 ch, const char *unit)
{
    if (!has(v, ch))
        add(o, " %s=?", name);
    else if (ch == SMCT_CH_BATT_MA)
        add(o, " %s=%d%s", name, (s32)v->p->ch[ch], unit);
    else
        add(o, " %s=%u%s", name, v->p->ch[ch], unit);
}

/* tenths of Kelvin as degC with one decimal */
static void temp(struct out *o, const struct view *v, const char *name, u32 ch)
{
    s32 dc = has(v, ch) ? (s32)v->p->ch[ch] - 2732 : 0;
    u32 mag = (u32)(dc < 0 ? -dc : dc);

    if (!has(v, ch))
        add(o, " %s=?", name);
    else
        add(o, " %s=%s%u.%uC", name, dc < 0 ? "-" : "", mag / 10, mag % 10);
}

/* the oldest read among the valid keys behind the channels of `chs` */
static void age(struct out *o, const struct view *v, const char *name, u32 chs)
{
    u32 worst = 0, n = 0;

    for (u32 i = 0; i < v->p->nent && i < SMCT_MAX_ENT; i++) {
        const struct smct_entry *e = &v->p->ent[i];
        u32 a = (u32)v->now_ms - e->stamp_ms;

        if (e->ch >= SMCT_CH_COUNT || !((chs >> e->ch) & 1u) || !has(v, e->ch) || !(e->flags & SMCT_EF_VALID))
            continue;
        n++;
        if (a < 0x80000000u && a > worst) /* a read that finished after the clock sample is not old */
            worst = a;
    }
    if (n)
        add(o, " %s=%ums", name, worst);
    else
        add(o, " %s=?", name);
}

static const char *mode_name(u32 m)
{
    static const char *const n[] = {[GUARD_DISARMED] = "DISARMED", [GUARD_NORMAL] = "NORMAL", [GUARD_CTRL] = "CTRL", [GUARD_EMERG] = "EMERG"};

    return m < sizeof n / sizeof n[0] ? n[m] : "?";
}

/* fl_why_name's texts (floor_lease.c), kept here so that the debug core links no EL2 object */
static const char *floor_why(u32 why)
{
    static const char *const n[] = {[FL_E_NOTEMP] = "no-gpu-reading", [FL_E_HOT] = "gpu-hot", [FL_E_GUARD] = "guard", [FL_E_EXPIRED] = "not-renewed", [FL_E_PARK] = "guest-stopped", [FL_E_UNREG] = "unregistered", [FL_E_STRAY] = "raised-without-lease"};

    return why < sizeof n / sizeof n[0] && n[why] ? n[why] : "?";
}

/* floor=none | idle | held:<ms left> | cleared:<why>, how often EL2 ended a lease, and how often it cleared a floor without one */
static void floor_text(struct out *o, const struct floor_lease *l, u64 now_ms)
{
    if (!l) {
        add(o, " floor=?");
        return;
    }
    switch (l->state) {
        case FL_ST_NONE:
            add(o, " floor=none");
            break;
        case FL_ST_IDLE:
            add(o, " floor=idle");
            break;
        case FL_ST_HELD:
            add(o, " floor=held:%lums", l->until_ms > now_ms ? l->until_ms - now_ms : 0UL);
            break;
        case FL_ST_CLEARED:
            add(o, " floor=cleared:%s", floor_why(l->why));
            break;
        default:
            add(o, " floor=?");
    }
    add(o, " floor_cleared=%u floor_stray=%u", l->cleared, l->stray);
}

#define BIT_OF(c) (1u << (c))

size_t dbg_power_format(const struct smct_page *p, const struct cpuperf_status *guard, const struct floor_lease *floor, u64 now_ms, char *buf, size_t cap)
{
    struct out o = {buf, cap, 0};
    struct view v = {p, now_ms, 0};
    u64 old = now_ms > p->ts_ms ? now_ms - p->ts_ms : 0;
    bool stale = !p->ts_ms || old > SMCT_STALE_MS;

    if (!cap)
        return 0;
    buf[0] = '\0';
    if (p->magic != SMCT_MAGIC || p->version != SMCT_VERSION) {
        add(&o, "power: no telemetry page\n");
        return o.len;
    }
    v.mask = stale ? 0 : p->valid_mask;
    add(&o, "power: page=%s", stale ? "stale" : p->flags & SMCT_F_DEAD ? "dead" : p->flags & SMCT_F_NOENG ? "noengine" : p->flags & SMCT_F_LIVE ? "live" : "empty");
    if (p->ts_ms)
        add(&o, " age=%lums", old);
    else
        add(&o, " age=?");
    num(&o, &v, "mains", SMCT_CH_MAINS, "");
    num(&o, &v, "charging", SMCT_CH_CHARGING, "");
    num(&o, &v, "batt", SMCT_CH_BATT_PCT, "%");
    num(&o, &v, "batt_i", SMCT_CH_BATT_MA, "mA");
    num(&o, &v, "batt_v", SMCT_CH_BATT_MV, "mV");
    temp(&o, &v, "batt_t", SMCT_CH_BATTERY);
    num(&o, &v, "psys", SMCT_CH_PSYS, "mW");
    num(&o, &v, "pdc", SMCT_CH_PDC, "mW");
    num(&o, &v, "lid", SMCT_CH_LID, "");
    num(&o, &v, "batt_full", SMCT_CH_BATT_FULL, "");
    temp(&o, &v, "gpu", SMCT_CH_GPU);
    temp(&o, &v, "gpu_hot", SMCT_CH_GPU_HOT);
    temp(&o, &v, "cpu", SMCT_CH_CPU);
    num(&o, &v, "fan0", SMCT_CH_FAN0, "rpm");
    num(&o, &v, "fan1", SMCT_CH_FAN1, "rpm");
    if (guard) {
        s32 t = guard->t_eff_mc;

        add(&o, " guard=%s", mode_name(guard->guard_mode));
        if (t == INT32_MAX || t == CPUPERF_ST_MC_UNKNOWN || t < 0)
            add(&o, " t_eff=?");
        else
            add(&o, " t_eff=%d.%dC", t / 1000, t % 1000 / 100);
    } else {
        add(&o, " guard=? t_eff=?");
    }
    floor_text(&o, floor, now_ms);
    age(&o, &v, "src_age", BIT_OF(SMCT_CH_MAINS) | BIT_OF(SMCT_CH_CHARGING) | BIT_OF(SMCT_CH_BATT_MA));
    age(&o, &v, "batt_age", BIT_OF(SMCT_CH_BATT_PCT) | BIT_OF(SMCT_CH_BATT_MV) | BIT_OF(SMCT_CH_BATTERY));
    age(&o, &v, "pwr_age", BIT_OF(SMCT_CH_PSYS) | BIT_OF(SMCT_CH_PDC));
    age(&o, &v, "gpu_age", BIT_OF(SMCT_CH_GPU) | BIT_OF(SMCT_CH_GPU_HOT));
    age(&o, &v, "cpu_age", BIT_OF(SMCT_CH_CPU));
    add(&o, " smc_ok=%u smc_err=%u smc_to=%u\n", p->reads_ok, p->reads_err, p->timeouts);
    return o.len;
}

size_t dbg_power_show(u64 addr, u64 guard_addr, u64 floor_addr, u64 now_ms, struct smct_page *scratch, struct cpuperf_status *gscratch, char *buf, size_t cap)
{
    struct out o = {buf, cap, 0};
    const u64 at_seq = addr + __builtin_offsetof(struct smct_page, seq);
    const struct cpuperf_status *g = NULL;
    struct floor_lease l;

    if (!cap)
        return 0;
    buf[0] = '\0';
    if (!addr) {
        add(&o, "power: not resident\n");
        return o.len;
    }
    for (u32 t = 0; t < RETRY; t++) {
        u32 before = 0, after = 0;

        if (dbg_mem_read(at_seq, &before, sizeof before) || (dbg_dmb(), dbg_mem_read(addr, scratch, sizeof *scratch)) || (dbg_dmb(), dbg_mem_read(at_seq, &after, sizeof after))) {
            add(&o, "power: unreadable\n");
            return o.len;
        }
        if (before == after && !(before & 1u) && scratch->seq == before) {
            if (guard_addr && dbg_cpuperf_read(guard_addr, gscratch) == DBG_CPUPERF_OK)
                g = gscratch;
            return dbg_power_format(scratch, g, floor_addr && !dbg_mem_read(floor_addr, &l, sizeof l) ? &l : NULL, now_ms, buf, cap);
        }
    }
    add(&o, "power: busy\n");
    return o.len;
}
