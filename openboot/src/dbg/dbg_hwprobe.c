/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* See dbg_hwprobe.h. Read-only by construction: the only access is the rd callback. Shim reason: Windows has no Apple DVFS or SMC driver;
 * exit path: stage 2 (ACPI CPPC with EL2-backed registers), later a native Windows driver. */
#include "dbg/dbg_hwprobe.h"
#include "dbg/dbg_util.h"
#include "dbg/dbg_agxpwr.h" /* AGXPWR_PS_GFX / AGXPWR_PS_ACTUAL / AGXPWR_PS_ON / AGXPWR_GPU_WIN: the PROVEN addresses and the on rule */
#include "adt.h"
#include "ptd_decode.h"
#include "soc/t6050/tsens_t6050.h"
#include "agx_crash.h"
#include "agx_diag_fmt.h" /* the text of the crash log and the ring tail, shared with the Windows driver (win/gpu/agxkmd/core) */
#include <stdarg.h>
#include <string.h>

/* The table is the plan's (design.md D§5.6 and amendment A7), taken as given, not
 * re-derived here: PSC words 0x210e20020, 0x211e20020, 0x212e20020, the cpm words 0x210e440f8, 0x211e440f8, 0x212e440f8 (read here, written by no
 * code path of this plan) and PTD0 0x284240000 as eight 32-bit words. What the values mean on the hardware is not decided here: the hw-queue
 * entry Q-BD1 asks for the printed lines. */
const struct hwprobe_row hwprobe_rows[] = {
    {"PSC0", 0x210e20020ULL, 8, 1},
    {"PSC1", 0x211e20020ULL, 8, 1},
    {"PSC2", 0x212e20020ULL, 8, 1},
    {"CPM0", 0x210e440f8ULL, 8, 1},
    {"CPM1", 0x211e440f8ULL, 8, 1},
    {"CPM2", 0x212e440f8ULL, 8, 1},
    {"PTD0", 0x284240000ULL, 4, 8},
};
const u32 hwprobe_nrows = sizeof hwprobe_rows / sizeof hwprobe_rows[0];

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

/* a cut text still ends in a newline */
static size_t finish(struct out *o)
{
    if (o->cap < 2) {
        o->buf[0] = 0;
        return 0;
    }
    if (o->len == 0 || o->buf[o->len - 1] != '\n') {
        if (o->len == o->cap - 1)
            o->len--;
        o->buf[o->len++] = '\n';
    }
    o->buf[o->len] = 0;
    return o->len;
}

static void add_val(struct out *o, u32 width, u64 v)
{
    if (width == 8)
        add(o, " 0x%016lx", (unsigned long)v);
    else
        add(o, " 0x%08x", (u32)v);
}

size_t dbg_hwprobe_format(const struct hwprobe_row *rows, u32 n, dbg_hwprobe_rd rd, void *ctx, char *buf, size_t cap)
{
    struct out o = {buf, cap, 0};

    if (cap == 0)
        return 0;
    add(&o, "hwprobe: rows %u read-only\n", rows ? n : 0u);
    if (!rd) {
        add(&o, "hwprobe: no reader\n");
        return finish(&o);
    }
    for (u32 i = 0; rows && i < n; i++) {
        const struct hwprobe_row *r = &rows[i];
        u64 v = 0, esr = 0;
        u32 k;

        if (!r->name || (r->width != 4 && r->width != 8) || r->count == 0) {
            add(&o, "hwprobe %s 0x%lx bad row\n", r->name ? r->name : "?", (unsigned long)r->pa);
            continue;
        }
        int rc = 0;

        for (k = 0; k < r->count; k++) {
            rc = rd(ctx, r->pa + (u64)k * r->width, r->width, &v, &esr);
            if (rc)
                break;
            if (k == 0)
                add(&o, "hwprobe %s 0x%lx =", r->name, (unsigned long)r->pa);
            add_val(&o, r->width, v);
        }
        if (k > 0)
            add(&o, "\n");
        if (rc == 2) {
            /* an SError is pending after this access: the word at k was not retried and is not printed */
            add(&o, "hwprobe %s 0x%lx serror\n", r->name, (unsigned long)(r->pa + (u64)k * r->width));
            break;
        }
        if (rc) {
            add(&o, "hwprobe %s 0x%lx fault esr=0x%lx\n", r->name, (unsigned long)(r->pa + (u64)k * r->width), (unsigned long)esr);
            break;
        }
    }
    return finish(&o);
}

/* Plan task BU2-2 (amendment round 2; design.md D§18 W1-W4). Each row address is
 * ptd_slot_pa(base, 0x4000, <ADT start slot>) (PROVEN, D§18 W1/W4): PMGR PTD DB base 0x284240000 for the first two rows (FAST-DIE-CE row 15
 * slots 0x258-0x259, FAST-DIE-TO-SMC row 22 slots 0x29a-0x2a2, ADT L5749), AON PTD peek window 0x28cde0000 for the other four (ADT L6171):
 * p0, m0, s0 families slots 0x16-0x40, m1 family 0x62-0x6f, SMTE/SMAN 0xe4-0xe6, RCU1 .. RCEX 0xfc-0x109. The AON rows use the peek window only
 * (ruling R2V-2, INFERRED side-effect free). No row reads the AON dashboard (window 0, base 0x28cdc0000), the update windows (0x284250000,
 * 0x28cdd0000) or the config window 0x28cdd8000. Meaning of every word except the decode list: UNRESOLVED U-B19 / U-B20. */
const struct hwprobe_row hwprobe_ptd_rows[] = {
    {"PTD16", 0x284242580ULL, 8, 4},
    {"PTD27", 0x2842429a0ULL, 8, 18},
    {"AONP", 0x28cde0160ULL, 8, 86},
    {"AONM1", 0x28cde0620ULL, 8, 28},
    {"AONSM", 0x28cde0e40ULL, 8, 6},
    {"AONRC", 0x28cde0fc0ULL, 8, 28},
};
const u32 hwprobe_ptd_nrows = sizeof hwprobe_ptd_rows / sizeof hwprobe_ptd_rows[0];

/* Decode list: the value is the word at pa, its metadata the next word. Every pa lies inside one row above (checked by position in ptd_scratch_idx).
 * TR caps: PROVEN encoding (CLPC at <kext address>), what the cap means is UNRESOLVED U-B20. Budgets: binary16 W, unit INFERRED-high (D§18 W2). */
struct ptd_dec {
    const char *name;
    u64 pa;
    bool tr;
};
static const struct ptd_dec ptd_dec_list[] = {
    {"p0TR", 0x28cde01a0ULL, true},  {"m0TR", 0x28cde02b0ULL, true},  {"p0Tr", 0x28cde0380ULL, true},
    {"m1TR", 0x28cde0660ULL, true},  {"RCP2", 0x28cde1000ULL, false}, {"RCP3", 0x28cde1010ULL, false},
    {"RCP4", 0x28cde1020ULL, false}, {"RCD0", 0x28cde1040ULL, false}, {"RCD2", 0x28cde1060ULL, false},
};

/* the words of a walk: the wrapper records every word that read cleanly, in table order, so the recorded prefix is the scratch prefix */
struct ptd_rec {
    dbg_hwprobe_rd rd;
    void *ctx;
    u64 *scratch;
    u32 cap, n;
};

static int ptd_rec_rd(void *ctx, u64 addr, u32 width, u64 *val, u64 *esr)
{
    struct ptd_rec *r = ctx;
    int rc = r->rd(r->ctx, addr, width, val, esr);

    if (rc == 0 && r->n < r->cap)
        r->scratch[r->n++] = *val;
    return rc;
}

/* index of the word at pa in the table-ordered scratch, or -1 when pa is not a word of the table */
static int ptd_scratch_idx(u64 pa)
{
    u32 base = 0;

    for (u32 i = 0; i < hwprobe_ptd_nrows; i++) {
        const struct hwprobe_row *r = &hwprobe_ptd_rows[i];

        if (pa >= r->pa && pa < r->pa + (u64)r->count * r->width && ((pa - r->pa) % r->width) == 0)
            return (int)(base + (u32)((pa - r->pa) / r->width));
        base += r->count;
    }
    return -1;
}

size_t dbg_hwprobe_format_ptd(dbg_hwprobe_rd rd, void *ctx, u64 *scratch, u32 nscratch, char *buf, size_t cap)
{
    struct ptd_rec rec = {rd, ctx, scratch, nscratch, 0};
    struct out o = {buf, cap, 0};

    if (cap == 0)
        return 0;
    if (!scratch || nscratch < HWPROBE_PTD_WORDS) {
        add(&o, "hwprobe: ptd scratch too small\n");
        return finish(&o);
    }
    o.len = dbg_hwprobe_format(hwprobe_ptd_rows, hwprobe_ptd_nrows, rd ? ptd_rec_rd : NULL, &rec, buf, cap);
    for (u32 i = 0; i < sizeof ptd_dec_list / sizeof ptd_dec_list[0]; i++) {
        const struct ptd_dec *d = &ptd_dec_list[i];
        int ix = ptd_scratch_idx(d->pa);
        struct ptd_meta m;

        if (ix < 0 || (u32)ix + 1 >= rec.n) {
            add(&o, "hwprobe dec %s not read\n", d->name);
            continue;
        }
        ptd_meta_decode(scratch[ix + 1], &m);
        if (d->tr)
            add(&o, "hwprobe dec %s q24=0x%08x alt=%u ts=0x%lx fl=%u\n", d->name, ptd_tr_limit_q24(scratch[ix]),
                ptd_tr_alt_reason(scratch[ix]) ? 1u : 0u, (unsigned long)m.ts, (u32)m.flags);
        else
            add(&o, "hwprobe dec %s mw=%u ts=0x%lx fl=%u\n", d->name, ptd_budget_mw(scratch[ix]), (unsigned long)m.ts, (u32)m.flags);
    }
    return finish(&o);
}

/* Plan task BU3-2 (amendment unknowns round 3; design.md D§20 X1). Each sample PA is
 * tsens_sample_pa(cluster, sub, idx) and each alarm PA tsens_alarm_pa(cluster, 0, 0) (PROVEN on the PMP side). Samples are at offset 0 of their
 * 0x200 slot, the alarm flag words at base + 0x1008: only offsets the PMP itself reads (ruling R3V-1). No row touches base + 0x1000, + 0x1004,
 * + 0x1014 or + 0x1018 (the set/clear and trip words). Samples first, P cluster first: PACC sub 0 idx 0 (ADT id 7 Tp00ci), MACC0 sub 0 idx 0
 * (id 30), MACC1 sub 0 idx 0 (id 50), PACC sub 1 idx 3 (id 19), PACC sub 2 idx 0 (id 24), MACC0 sub 1 idx 3 (id 39), MACC0 sub 2 idx 0 (id 41),
 * MACC1 sub 1 idx 3 (id 59), MACC1 sub 2 idx 0 (id 61); then the alarm flags of sub 0 idx 0 of PACC, MACC0, MACC1. AP readability, validity
 * without the PMP and the unit of the sample: UNRESOLVED (HWQ-B-U21-1). */
const struct hwprobe_row hwprobe_tsens_rows[] = {
    {"TSP0", 0x212ee4000ULL, 4, 1},   {"TSM0", 0x210ee4000ULL, 4, 1},   {"TSM1", 0x211ee4000ULL, 4, 1},
    {"TSP1", 0x212eec600ULL, 4, 1},   {"TSP2", 0x212ef4000ULL, 4, 1},   {"TSM0S1", 0x210eec600ULL, 4, 1},
    {"TSM0S2", 0x210ef4000ULL, 4, 1}, {"TSM1S1", 0x211eec600ULL, 4, 1}, {"TSM1S2", 0x211ef4000ULL, 4, 1},
    {"ALP0", 0x212ee1008ULL, 4, 1},   {"ALM0", 0x210ee1008ULL, 4, 1},   {"ALM1", 0x211ee1008ULL, 4, 1},
};
const u32 hwprobe_tsens_nrows = sizeof hwprobe_tsens_rows / sizeof hwprobe_tsens_rows[0];

/* the site behind each row, in table order (the alarm rows name sub 0 idx 0 of their cluster); the row's scratch index is its position
 * because every row has count 1 */
struct tsens_dec {
    u8 cluster, sub, idx;
    bool alarm;
};
static const struct tsens_dec tsens_dec_list[] = {
    {TSENS_PACC, 0, 0, false},  {TSENS_MACC0, 0, 0, false}, {TSENS_MACC1, 0, 0, false}, {TSENS_PACC, 1, 3, false},
    {TSENS_PACC, 2, 0, false},  {TSENS_MACC0, 1, 3, false}, {TSENS_MACC0, 2, 0, false}, {TSENS_MACC1, 1, 3, false},
    {TSENS_MACC1, 2, 0, false}, {TSENS_PACC, 0, 0, true},   {TSENS_MACC0, 0, 0, true},  {TSENS_MACC1, 0, 0, true},
};

static const struct tsens_site *tsens_find(u32 cluster, u32 sub, u32 idx)
{
    for (u32 i = 0; i < TSENS_NSITES; i++)
        if (tsens_sites[i].cluster == cluster && tsens_sites[i].sub == sub && tsens_sites[i].idx == idx)
            return &tsens_sites[i];
    return NULL;
}

size_t dbg_hwprobe_format_tsens(dbg_hwprobe_rd rd, void *ctx, u64 *scratch, u32 nscratch, char *buf, size_t cap)
{
    struct ptd_rec rec = {rd, ctx, scratch, nscratch, 0};
    struct out o = {buf, cap, 0};

    if (cap == 0)
        return 0;
    if (!scratch || nscratch < HWPROBE_TSENS_WORDS) {
        add(&o, "hwprobe: tsens scratch too small\n");
        return finish(&o);
    }
    o.len = dbg_hwprobe_format(hwprobe_tsens_rows, hwprobe_tsens_nrows, rd ? ptd_rec_rd : NULL, &rec, buf, cap);
    for (u32 i = 0; i < hwprobe_tsens_nrows; i++) {
        const struct tsens_dec *d = &tsens_dec_list[i];
        const char *name = hwprobe_tsens_rows[i].name;

        if (i >= rec.n) {
            add(&o, "hwprobe dec %s not read\n", name);
            continue;
        }
        if (d->alarm) {
            add(&o, "hwprobe dec %s al0=%u al1=%u\n", name, (u32)((scratch[i] >> 24) & 1), (u32)((scratch[i] >> 25) & 1));
        } else {
            const struct tsens_site *site = tsens_find(d->cluster, d->sub, d->idx);
            struct tsens_sample s;

            tsens_decode((u32)scratch[i], &s);
            if (!site) { /* not reachable with the fixed table; reported, never guessed */
                add(&o, "hwprobe dec %s no site\n", name);
                continue;
            }
            add(&o, "hwprobe dec %s id=%u valid=%u t64=%d mC=%d calmC=%d\n", name, (u32)site->adt_id, s.valid ? 1u : 0u, s.t64,
                tsens_t64_to_mc(s.t64), tsens_cal_mc(s.t64, site->cal64));
        }
    }
    return finish(&o);
}

/* ---- `hwprobe agxmem` (T-MEM, hw-queue.md:2305; hardware gate HWQ-A25 with the Q-A3 addendum). Read-only walk of the
 * four iBoot-owned GPU DRAM pages the live ADT /arm-io/sgx publishes (region ids 8/217/52/56, the S1-B inventory);
 * every PA comes from the ADT pair, never a constant. Contract and line formats: dbg_hwprobe.h. No MMIO, no write:
 * the only accesses are io->readable and io->rd. */

/* the four regions in answer order, with the spans the walks read. The property names are the same strings
 * el2_agx_map.c resolves for the S1-B allow list (agx_rsv_prop, PROVEN): the gate and this probe must agree. */
struct agxmem_region {
    const char *name; /* the ADT property stem and the diagnostic name */
    const char *walk; /* the answer row name */
    const char *base_prop;
    const char *size_prop;
    u64 span;   /* bytes this walk reads at base */
    u8 walk_id; /* the dispatcher below: no string compares in this file (the boundary rule) */
};

enum { AGXMEM_WALK_TTBAT = 0, AGXMEM_WALK_SHL2, AGXMEM_WALK_FWROOT, AGXMEM_WALK_HANDOFF };

static const struct agxmem_region agxmem_regions[] = {
    { "gpu-region", "ttbat", "gpu-region-base", "gpu-region-size", 64, AGXMEM_WALK_TTBAT },
    { "gfx-shared-l2-region", "shl2", "gfx-shared-l2-region-base", "gfx-shared-l2-region-size", 0x4000, AGXMEM_WALK_SHL2 },
    { "gfx-shared-region", "fwroot", "gfx-shared-region-base", "gfx-shared-region-size", 64 * 8, AGXMEM_WALK_FWROOT },
    { "gfx-handoff", "handoff", "gfx-handoff-base", "gfx-handoff-size", 0x640, AGXMEM_WALK_HANDOFF },
};

/* the room every line keeps behind it: the truncation stop line, or the fault/serror pair plus its stop line,
 * must always fit without add() ever having to cut (add cuts silently; the reserve makes that unreachable) */
#define AGXMEM_STOP_MAX 160u

/* true when a line of at most `line` bytes may still be written, leaving AGXMEM_STOP_MAX and the NUL behind it */
static bool agxmem_room(struct out *o, size_t line)
{
    return o->cap - o->len >= line + AGXMEM_STOP_MAX + 1;
}

/* the fault/serror end of the whole command: the item's line, then the explicit stop; nothing after it is read */
static int agxmem_fault(struct out *o, const char *walk, u64 pa, int rc, u64 esr)
{
    if (rc == 2)
        add(o, "hwprobe agxmem %s 0x%lx serror\n", walk, (unsigned long)pa);
    else
        add(o, "hwprobe agxmem %s 0x%lx fault esr=0x%lx\n", walk, (unsigned long)pa, (unsigned long)esr);
    add(o, "hwprobe agxmem: stop at %s 0x%lx, no later reads\n", walk, (unsigned long)pa);
    return 1; /* the walk stops, wherever it was */
}

enum { AGXMEM_WALK_OK = 0, AGXMEM_WALK_STOP };

/* the TTBAT: four ctx records of two qwords at gpu-region-base (the 64 bytes the task names) */
static int agxmem_walk_ttbat(struct out *o, const struct agxmem_io *io, u64 base)
{
    for (u32 n = 0; n < 4; n++) {
        u64 q0 = 0, q1 = 0, esr = 0;
        int rc;

        if (!agxmem_room(o, 80)) {
            add(o, "hwprobe agxmem: stopped before ttbat[ctx%u], reply full\n", n);
            return AGXMEM_WALK_STOP;
        }
        rc = io->rd(io->ctx, base + 16 * n, 8, &q0, &esr);
        if (rc)
            return agxmem_fault(o, "ttbat", base + 16 * n, rc, esr);
        rc = io->rd(io->ctx, base + 16 * n + 8, 8, &q1, &esr);
        if (rc) {
            /* the qword that read stays printed, then the stop: the same rule as the fixed tables */
            add(o, "hwprobe agxmem ttbat ctx%u: 0x%016lx\n", n, (unsigned long)q0);
            return agxmem_fault(o, "ttbat", base + 16 * n + 8, rc, esr);
        }
        add(o, "hwprobe agxmem ttbat ctx%u: 0x%016lx 0x%016lx\n", n, (unsigned long)q0, (unsigned long)q1);
    }
    return AGXMEM_WALK_OK;
}

/* the non-zero scan of the shared-L2 page (16 KiB) and of the first 64 qwords of gfx-shared-region: every
 * non-zero qword prints; an all-zero shared-L2 page prints its `all zero` line only when the whole page read */
static int agxmem_walk_scan(struct out *o, const struct agxmem_io *io, u64 base, u64 span, const char *row, bool all_zero_line)
{
    bool nz = false;

    for (u64 off = 0; off < span; off += 8) {
        u64 v = 0, esr = 0;
        int rc = io->rd(io->ctx, base + off, 8, &v, &esr);

        if (rc)
            return agxmem_fault(o, row, base + off, rc, esr);
        if (!v)
            continue;
        nz = true;
        if (!agxmem_room(o, 64)) {
            add(o, "hwprobe agxmem: stopped before %s[0x%lx], reply full\n", row, (unsigned long)off);
            return AGXMEM_WALK_STOP;
        }
        add(o, "hwprobe agxmem %s[0x%lx] = 0x%016lx\n", row, (unsigned long)off, (unsigned long)v);
    }
    if (all_zero_line && !nz)
        add(o, "hwprobe agxmem shl2: all zero\n");
    return AGXMEM_WALK_OK;
}

/* the handoff qwords the task names: 0x00..0x78 and 0x600..0x640, every value printed, zero included */
static int agxmem_walk_handoff(struct out *o, const struct agxmem_io *io, u64 base)
{
    static const struct {
        u64 first, end;
    } runs[] = { { 0x00, 0x80 }, { 0x600, 0x640 } };

    for (u32 r = 0; r < sizeof runs / sizeof runs[0]; r++)
        for (u64 off = runs[r].first; off < runs[r].end; off += 8) {
            u64 v = 0, esr = 0;
            int rc;

            if (!agxmem_room(o, 64)) {
                add(o, "hwprobe agxmem: stopped before handoff[0x%lx], reply full\n", (unsigned long)off);
                return AGXMEM_WALK_STOP;
            }
            rc = io->rd(io->ctx, base + off, 8, &v, &esr);
            if (rc)
                return agxmem_fault(o, "handoff", base + off, rc, esr);
            add(o, "hwprobe agxmem handoff[0x%lx] = 0x%016lx\n", (unsigned long)off, (unsigned long)v);
        }
    return AGXMEM_WALK_OK;
}

/* the ADT pair of one region; *half set when exactly one property is present or mis-sized (an ADT shape error) */
static bool agxmem_resolve(const void *adt, int sgx, const struct agxmem_region *r, u64 *base, u64 *size, bool *half)
{
    u32 lb = 0, ls = 0;
    const u8 *pb = adt_getprop(adt, sgx, r->base_prop, &lb);
    const u8 *ps = adt_getprop(adt, sgx, r->size_prop, &ls);
    bool have_base = pb && lb == sizeof *base;
    bool have_size = ps && ls == sizeof *size;

    *half = have_base != have_size;
    if (*half || !have_base)
        return false;
    /* the ADT integers are taken as the raw 8 bytes, exactly as el2_agx_map_fill_adt reads them (same pairs) */
    memcpy(base, pb, sizeof *base);
    memcpy(size, ps, sizeof *size);
    return true;
}

size_t dbg_hwprobe_format_agxmem(const void *adt, const struct agxmem_io *io, char *buf, size_t cap)
{
    struct out o = {buf, cap, 0};
    bool stopped = false;
    int sgx;

    if (cap == 0)
        return 0;
    if (!io || !io->rd) {
        add(&o, "hwprobe agxmem: no reader, nothing read\n");
        return finish(&o);
    }
    if (!io->readable) {
        add(&o, "hwprobe agxmem: no EL2-readability gate, nothing read\n");
        return finish(&o);
    }
    if (cap < AGXMEM_MIN_CAP) {
        add(&o, "hwprobe agxmem: reply room %u < %u, nothing read\n", (u32)cap, (u32)AGXMEM_MIN_CAP);
        return finish(&o);
    }
    sgx = adt ? adt_path_offset(adt, "/arm-io/sgx") : -1;
    if (sgx < 0) {
        add(&o, "hwprobe agxmem: /arm-io/sgx not in the ADT, nothing read\n");
        return finish(&o);
    }
    for (u32 i = 0; i < sizeof agxmem_regions / sizeof agxmem_regions[0] && !stopped; i++) {
        const struct agxmem_region *r = &agxmem_regions[i];
        u64 base = 0, size = 0;
        bool half = false;
        int rc;

        if (!agxmem_resolve(adt, sgx, r, &base, &size, &half)) {
            if (half)
                add(&o, "hwprobe agxmem: %s has only half the base/size pair in the ADT, %s skipped\n", r->name, r->walk);
            else
                add(&o, "hwprobe agxmem: %s base/size not in the ADT, %s skipped\n", r->name, r->walk);
            continue;
        }
        if (!agxmem_room(&o, 80)) {
            add(&o, "hwprobe agxmem: stopped before %s, reply full\n", r->name);
            break;
        }
        add(&o, "hwprobe agxmem %s 0x%lx+0x%lx\n", r->name, (unsigned long)base, (unsigned long)size);
        if (base + size < base || size < r->span) {
            add(&o, "hwprobe agxmem: %s size 0x%lx cannot hold the %s span 0x%lx, %s skipped\n",
                r->name, (unsigned long)size, r->walk, (unsigned long)r->span, r->walk);
            continue;
        }
        /* the S1-B rule: no load before the page is known EL2-readable; a failed gate skips this walk only */
        if (!io->readable(io->ctx, base, r->span)) {
            add(&o, "hwprobe agxmem: %s not EL2-readable at EL2, %s skipped\n", r->name, r->walk);
            continue;
        }
        switch (r->walk_id) {
        case AGXMEM_WALK_TTBAT:
            rc = agxmem_walk_ttbat(&o, io, base);
            break;
        case AGXMEM_WALK_SHL2:
            rc = agxmem_walk_scan(&o, io, base, r->span, "shl2", true);
            break;
        case AGXMEM_WALK_FWROOT:
            rc = agxmem_walk_scan(&o, io, base, r->span, "fwroot", false);
            break;
        default:
            rc = agxmem_walk_handoff(&o, io, base);
            break;
        }
        stopped = rc != AGXMEM_WALK_OK;
    }
    if (!stopped)
        add(&o, "hwprobe agxmem: done\n");
    return finish(&o);
}

/* ---- `hwprobe agxstat` (S1-H2-INIT gate): the fixed status answer; ps_gfx first, the three H1 rows only when GFX is
 * on. Read-only: the only access is rd. Contract and line formats: dbg_hwprobe.h. ---- */

struct agxstat_row {
    const char *name;
    u64 pa;
    u8 width; /* 4 or 8 bytes */
};

/* the H1 identity rows (S0: ASC MMIO 0x2302600000/0x88000 with CPU_CONTROL +0x44, UAT enable 0x2300d08000, RVBAR
 * 0x2302050000/8), the same offsets as dbg_agxpwr.c agxpwr_rows[] and the same on rule */
static const struct agxstat_row agxstat_rows[] = {
    {"asc_cpu_control", AGXPWR_GPU_WIN + 0x2600044ULL, 4},
    {"uat_enable", AGXPWR_GPU_WIN + 0xd08000ULL, 4},
    {"rvbar", AGXPWR_GPU_WIN + 0x2050000ULL, 8},
};

size_t dbg_hwprobe_format_agxstat(dbg_hwprobe_rd rd, void *ctx, char *buf, size_t cap)
{
    struct out o = {buf, cap, 0};
    u64 v = 0, esr = 0;
    int rc;

    if (cap == 0)
        return 0;
    if (!rd) {
        add(&o, "hwprobe agxstat: no reader, nothing read\n");
        return finish(&o);
    }
    if (cap < AGXSTAT_MIN_CAP) {
        add(&o, "hwprobe agxstat: reply room %u < %u, nothing read\n", (u32)cap, (u32)AGXSTAT_MIN_CAP);
        return finish(&o);
    }
    /* ps_gfx first, the gate of every GPU-window row (the agxpwr rule) */
    rc = rd(ctx, AGXPWR_PS_GFX, 4, &v, &esr);
    if (rc) {
        if (rc == 2)
            add(&o, "hwprobe agxstat ps_gfx 0x%lx serror\n", (unsigned long)AGXPWR_PS_GFX);
        else
            add(&o, "hwprobe agxstat ps_gfx 0x%lx fault esr=0x%lx\n", (unsigned long)AGXPWR_PS_GFX, (unsigned long)esr);
        add(&o, "hwprobe agxstat: stop at ps_gfx 0x%lx, no later reads\n", (unsigned long)AGXPWR_PS_GFX);
        return finish(&o);
    }
    add(&o, "hwprobe agxstat ps_gfx 0x%lx = 0x%08x\n", (unsigned long)AGXPWR_PS_GFX, (u32)v);
    if ((v & AGXPWR_PS_ACTUAL) != (u64)AGXPWR_PS_ON << 4) {
        add(&o, "hwprobe agxstat: stop, ps_gfx 0x%08x bits 7:4 are not 0xf (GFX off); no GPU window read\n", (u32)v);
        return finish(&o);
    }
    for (u32 i = 0; i < sizeof agxstat_rows / sizeof agxstat_rows[0]; i++) {
        const struct agxstat_row *r = &agxstat_rows[i];

        rc = rd(ctx, r->pa, r->width, &v, &esr);
        if (rc == 2)
            add(&o, "hwprobe agxstat %s 0x%lx serror\n", r->name, (unsigned long)r->pa);
        else if (rc)
            add(&o, "hwprobe agxstat %s 0x%lx fault esr=0x%lx\n", r->name, (unsigned long)r->pa, (unsigned long)esr);
        else if (r->width == 8)
            add(&o, "hwprobe agxstat %s 0x%lx = 0x%016lx\n", r->name, (unsigned long)r->pa, (unsigned long)v);
        else
            add(&o, "hwprobe agxstat %s 0x%lx = 0x%08x\n", r->name, (unsigned long)r->pa, (u32)v);
        if (rc) {
            add(&o, "hwprobe agxstat: stop at %s 0x%lx, no later reads\n", r->name, (unsigned long)r->pa);
            return finish(&o);
        }
    }
    add(&o, "hwprobe agxstat: done, GFX on\n");
    return finish(&o);
}

/* ---- `hwprobe agxlog` (H2-INIT6 P-LOG): the bounded read-only reader of the KMD's guest-RAM log mirror. The
 * page layout is the contract of win/gpu/agxkmd/core/agx_logbuf.h (written once on the KMD side): a 24-byte header
 * (u64 magic, u64 next_seq, u32 count, u32 reserved) and 80 fixed 192-byte records at +24 + i*192. Read-only:
 * the only accesses are io->readable and io->rd. Contract and line formats: dbg_hwprobe.h. ---- */

#define AGXLOG_MAGIC   0x4147584c4f470001ULL
#define AGXLOG_MAX     80u
#define AGXLOG_TEXT    184u
#define AGXLOG_REC     192u
#define AGXLOG_DATA    24u /* header bytes: magic 8, next_seq 8, count 4, reserved 4 */

_Static_assert(AGXLOG_DATA + AGXLOG_MAX * AGXLOG_REC <= 0x4000, "agxlog records fit the 16 KiB page");

/* the room every stop line keeps behind a line (the longest stop is a rec fault pair plus its stop line) */
#define AGXLOG_STOP_MAX 160u

static bool agxlog_room(struct out *o, size_t line)
{
    return o->cap - o->len >= line + AGXLOG_STOP_MAX + 1;
}

/* one guarded 8-byte read at pa: 0 ok, 1 fault/serror line + stop line (returns nonzero), answering whether the walk continues */
static int agxlog_rd8(struct out *o, const struct agxlog_io *io, u64 pa, const char *what, const char *stopwhat, u64 *val)
{
    u64 esr = 0;
    int rc = io->rd(io->ctx, pa, 8, val, &esr);

    if (rc == 2)
        add(o, "hwprobe agxlog %s 0x%lx serror\n", what, (unsigned long)pa);
    else if (rc)
        add(o, "hwprobe agxlog %s 0x%lx fault esr=0x%lx\n", what, (unsigned long)pa, (unsigned long)esr);
    if (rc)
        add(o, "hwprobe agxlog: stop at %s 0x%lx, no later reads\n", stopwhat, (unsigned long)pa);
    return rc;
}

size_t dbg_hwprobe_format_agxlog(const void *adt, const struct agxlog_io *io, char *buf, size_t cap)
{
    struct out o = {buf, cap, 0};
    u64 base = 0, size = 0, logpa = 0, magic = 0, next_seq = 0, count_rsv = 0;
    u32 count;
    int sgx, rc;

    if (cap == 0)
        return 0;
    if (!io || !io->rd) {
        add(&o, "hwprobe agxlog: no reader, nothing read\n");
        return finish(&o);
    }
    if (!io->readable) {
        add(&o, "hwprobe agxlog: no EL2-readability gate, nothing read\n");
        return finish(&o);
    }
    if (cap < AGXLOG_MIN_CAP) {
        add(&o, "hwprobe agxlog: reply room %u < %u, nothing read\n", (u32)cap, (u32)AGXLOG_MIN_CAP);
        return finish(&o);
    }
    sgx = adt ? adt_path_offset(adt, "/arm-io/sgx") : -1;
    if (sgx < 0) {
        add(&o, "hwprobe agxlog: /arm-io/sgx not in the ADT, nothing read\n");
        return finish(&o);
    }
    {
        u32 lb = 0, ls = 0;
        const u8 *pb = adt_getprop(adt, sgx, "gfx-handoff-base", &lb);
        const u8 *ps = adt_getprop(adt, sgx, "gfx-handoff-size", &ls);

        if ((pb != NULL) != (ps != NULL) || lb != sizeof base || ls != sizeof size) {
            add(&o, "hwprobe agxlog: gfx-handoff base/size not in the ADT, nothing read\n");
            return finish(&o);
        }
        memcpy(&base, pb, sizeof base);
        memcpy(&size, ps, sizeof size);
    }
    if (size < 0x18) {
        add(&o, "hwprobe agxlog: gfx-handoff size 0x%lx cannot hold +0x10, nothing read\n", (unsigned long)size);
        return finish(&o);
    }
    if (!io->readable(io->ctx, base + 0x10, 8)) {
        add(&o, "hwprobe agxlog: gfx-handoff not EL2-readable at EL2, nothing read\n");
        return finish(&o);
    }
    rc = agxlog_rd8(&o, io, base + 0x10, "handoff+0x10", "handoff+0x10", &logpa);
    if (rc)
        return finish(&o);
    add(&o, "hwprobe agxlog handoff+0x10 0x%lx = 0x%016lx\n", (unsigned long)(base + 0x10), (unsigned long)logpa);
    if (logpa == 0 && size >= 0x4000 && io->readable(io->ctx, base + 0x3ff8, 8)) {
        /* a ladder that starts the firmware publishes at the tail of the page instead (agx_handoff.h AGX_HANDOFF_OFF_LOGBUF_LIVE) */
        u64 live = 0, esr = 0;

        if (io->rd(io->ctx, base + 0x3ff8, 8, &live, &esr) != 0)
            live = 0; /* the tail slot is optional: a read that does not complete leaves the +0x10 answer as it is */
        if (live != 0) {
            add(&o, "hwprobe agxlog handoff+0x3ff8 0x%lx = 0x%016lx\n", (unsigned long)(base + 0x3ff8), (unsigned long)live);
            logpa = live;
        }
    }
    if (logpa == 0) {
        /* M1 hang hunt (test aid): the KMD's breadcrumb page lives at +0x4000 of the reserved range of the M5 Pro guest (0x10b56c00000, uefi_launch.c), not behind a handoff slot, so it is readable while the guest is stuck */
        logpa = 0x10b56c04000ULL;
        add(&o, "hwprobe agxlog: handoff+0x10 = 0, trying the reserved-range crumb page 0x%lx\n", (unsigned long)logpa);
    }
    if (logpa == 0) {
        add(&o, "hwprobe agxlog: stop, log PA not published (handoff+0x10 = 0), nothing read\n");
        return finish(&o);
    }
    if (logpa & 0xfff) {
        add(&o, "hwprobe agxlog: stop, log PA 0x%lx not 4 KiB aligned, nothing read\n", (unsigned long)logpa);
        return finish(&o);
    }
    if (!agxlog_room(&o, 96)) {
        add(&o, "hwprobe agxlog: stopped before log 0x%lx, reply full\n", (unsigned long)logpa);
        return finish(&o);
    }
    if (!io->readable(io->ctx, logpa, 0x4000)) {
        add(&o, "hwprobe agxlog: log page 0x%lx not EL2-readable at EL2, nothing read\n", (unsigned long)logpa);
        return finish(&o);
    }
    if (agxlog_rd8(&o, io, logpa + 0x00, "log", "log", &magic))
        return finish(&o);
    add(&o, "hwprobe agxlog log 0x%lx magic 0x%016lx\n", (unsigned long)logpa, (unsigned long)magic);
    if (magic != AGXLOG_MAGIC) {
        add(&o, "hwprobe agxlog: stop, bad magic 0x%016lx, no later reads\n", (unsigned long)magic);
        return finish(&o);
    }
    if (agxlog_rd8(&o, io, logpa + 0x08, "log", "log", &next_seq))
        return finish(&o);
    add(&o, "hwprobe agxlog log 0x%lx next_seq %lu\n", (unsigned long)logpa, (unsigned long)next_seq);
    if (agxlog_rd8(&o, io, logpa + 0x10, "log", "log", &count_rsv))
        return finish(&o);
    count = (u32)count_rsv;
    add(&o, "hwprobe agxlog log 0x%lx count %u\n", (unsigned long)logpa, count);
    if (count > AGXLOG_MAX) {
        add(&o, "hwprobe agxlog: stop, bad count %u, no later reads\n", count);
        return finish(&o);
    }
    for (u32 i = 0; i < count; i++) {
        u64 hdr = 0, text_q[(AGXLOG_TEXT + 8) / 8];
        u32 seq;
        u16 len;
        u64 recpa = logpa + AGXLOG_DATA + (u64)i * AGXLOG_REC;
        char text[AGXLOG_TEXT];
        char what[24], stopwhat[24];
        size_t nq, t;

        if (!agxlog_room(&o, 24 + AGXLOG_TEXT)) {
            add(&o, "hwprobe agxlog: stopped before rec%u, reply full\n", i);
            return finish(&o);
        }
        dbg_snprintf(what, sizeof what, "rec%u hdr", i);
        dbg_snprintf(stopwhat, sizeof stopwhat, "rec%u", i);
        if (agxlog_rd8(&o, io, recpa, what, stopwhat, &hdr))
            return finish(&o);
        seq = (u32)hdr;
        len = (u16)(hdr >> 32);
        if (len > AGXLOG_TEXT - 1) {
            add(&o, "hwprobe agxlog: stop, rec%u len %u over %u, no later reads\n", i, (u32)len, (u32)(AGXLOG_TEXT - 1));
            return finish(&o);
        }
        nq = ((u64)len + 1 + 7) / 8; /* the qwords holding text[0..len] incl. the NUL */
        for (size_t q = 0; q < nq; q++) {
            dbg_snprintf(what, sizeof what, "rec%u text", i);
            if (agxlog_rd8(&o, io, recpa + 8 + q * 8, what, stopwhat, &text_q[q]))
                return finish(&o);
        }
        memcpy(text, text_q, len);
        text[len] = (char)((const u8 *)text_q)[len]; /* the NUL position, checked below */
        if (text[len] != 0) {
            add(&o, "hwprobe agxlog: stop, rec%u not NUL-terminated, no later reads\n", i);
            return finish(&o);
        }
        /* sanitize into a single line: control bytes and DEL print as '?' */
        for (t = 0; t < len; t++)
            if ((u8)text[t] < 0x20 || (u8)text[t] == 0x7f)
                text[t] = '?';
        add(&o, "hwprobe agxlog rec%u seq=%lu %s\n", i, (unsigned long)seq, text);
    }
    add(&o, "hwprobe agxlog: done, %u records\n", count);
    return finish(&o);
}

/* ---- `hwprobe gpu` (the hazard list 13): the read-only GPU / ASC dump of a hung guest. Contract and line formats: dbg_hwprobe.h. ---- */

struct gpurow {
    const char *name;
    u64 pa;
    u8 width;
};

/* ASC window 0x2302600000 (CPU_CONTROL +0x44, CPU_STATUS +0x48, IDLE_STATUS +0x8000: win/gpu/agxkmd/core/agx_regs.h), the GPU MMU first-fault record words (+0xd8c0 status, +0xd8c8 address word; the kext writes a select
 * at +0xd800 first, this dump does NOT: the words are shown as they stand), UAT enable and RVBAR as `hwprobe agxstat` reads them */
static const struct gpurow gpu_rows[] = {
    {"asc_cpu_control", AGXPWR_GPU_WIN + 0x2600044ULL, 4},
    {"asc_cpu_status", AGXPWR_GPU_WIN + 0x2600048ULL, 4},
    {"asc_idle_status", AGXPWR_GPU_WIN + 0x2608000ULL, 4},
    {"mmu_fault_stat", AGXPWR_GPU_WIN + 0xd8c0ULL, 8},
    {"mmu_fault_addr", AGXPWR_GPU_WIN + 0xd8c8ULL, 8},
    {"uat_enable", AGXPWR_GPU_WIN + 0xd08000ULL, 4},
    {"rvbar", AGXPWR_GPU_WIN + 0x2050000ULL, 8},
};

struct gpu_mem {
    const struct agxlog_io *io;
    bool dead;      /* a fault / SError ended the reads */
    u64 fault_pa;
    int fault_rc;
    u64 esr;
};

/* n bytes (a multiple of 8, 8-aligned pa) into dst through 8-byte guarded loads; 0 = ok */
static int gpu_copy(struct gpu_mem *m, u64 pa, u8 *dst, size_t n)
{
    for (size_t i = 0; i < n; i += 8) {
        u64 v = 0, esr = 0;
        int rc;

        if (m->dead)
            return -1;
        rc = m->io->rd(m->io->ctx, pa + i, 8, &v, &esr);
        if (rc) {
            m->dead = true;
            m->fault_pa = pa + i;
            m->fault_rc = rc;
            m->esr = esr;
            return -1;
        }
        memcpy(dst + i, &v, 8);
    }
    return 0;
}

struct gpu_ringctx {
    struct gpu_mem *m;
    u64 data;
};

static int gpu_ring_fetch(void *ctx, uint32_t idx, uint8_t e[AGX_DIAG_ENTRY])
{
    struct gpu_ringctx *c = ctx;

    return gpu_copy(c->m, c->data + (u64)idx * AGX_DIAG_ENTRY, e, AGX_DIAG_ENTRY) == 0;
}

static bool gpu_stop(struct out *o, const struct gpu_mem *m, const char *name)
{
    if (!m->dead)
        return false;
    add(o, "hwprobe gpu %s 0x%lx %s esr=0x%lx\n", name, (unsigned long)m->fault_pa, m->fault_rc == 2 ? "serror" : "fault", (unsigned long)m->esr);
    add(o, "hwprobe gpu: stop at %s 0x%lx, no later reads\n", name, (unsigned long)m->fault_pa);
    return true;
}

size_t dbg_hwprobe_format_gpu(const struct gpu_args *a, const struct agxlog_io *io, u8 *scratch, size_t nscratch, char *buf, size_t cap)
{
    struct out o = {buf, cap, 0};
    struct gpu_mem m = {io, false, 0, 0, 0};
    struct agx_dsink sk;
    u64 v = 0, esr = 0;
    int rc;

    if (cap == 0)
        return 0;
    if (!io || !io->rd || !io->readable || !a) {
        add(&o, "hwprobe gpu: no reader, nothing read\n");
        return finish(&o);
    }
    if (cap < GPU_MIN_CAP) {
        add(&o, "hwprobe gpu: reply room %u < %u, nothing read\n", (u32)cap, (u32)GPU_MIN_CAP);
        return finish(&o);
    }
    if ((a->crash_pa && (!scratch || nscratch < GPU_CRASH_MAX)) || (a->ring_hdr && a->ring_data && a->slots > GPU_RING_MAX_SLOTS)) {
        add(&o, "hwprobe gpu: bad arguments (scratch %u, slots %u > %u), nothing read\n", (u32)nscratch, (u32)a->slots, (u32)GPU_RING_MAX_SLOTS);
        return finish(&o);
    }
    add(&o, "hwprobe gpu: read-only\n");
    /* 1. the GPU and ASC words, gated by ps_gfx like every GPU-window row */
    rc = io->rd(io->ctx, AGXPWR_PS_GFX, 4, &v, &esr);
    if (rc) {
        add(&o, "hwprobe gpu ps_gfx 0x%lx %s esr=0x%lx\n", (unsigned long)AGXPWR_PS_GFX, rc == 2 ? "serror" : "fault", (unsigned long)esr);
        add(&o, "hwprobe gpu: stop at ps_gfx 0x%lx, no later reads\n", (unsigned long)AGXPWR_PS_GFX);
        return finish(&o);
    }
    add(&o, "hwprobe gpu ps_gfx 0x%lx = 0x%08x\n", (unsigned long)AGXPWR_PS_GFX, (u32)v);
    if ((v & AGXPWR_PS_ACTUAL) != (u64)AGXPWR_PS_ON << 4) {
        add(&o, "hwprobe gpu: GFX off (ps_gfx bits 7:4 are not 0xf), no GPU window read\n");
    } else {
        for (u32 i = 0; i < sizeof gpu_rows / sizeof gpu_rows[0]; i++) {
            const struct gpurow *r = &gpu_rows[i];

            rc = io->rd(io->ctx, r->pa, r->width, &v, &esr);
            if (rc) {
                add(&o, "hwprobe gpu %s 0x%lx %s esr=0x%lx\n", r->name, (unsigned long)r->pa, rc == 2 ? "serror" : "fault", (unsigned long)esr);
                add(&o, "hwprobe gpu: stop at %s 0x%lx, no later reads\n", r->name, (unsigned long)r->pa);
                return finish(&o);
            }
            if (r->width == 8)
                add(&o, "hwprobe gpu %s 0x%lx = 0x%016lx\n", r->name, (unsigned long)r->pa, (unsigned long)v);
            else
                add(&o, "hwprobe gpu %s 0x%lx = 0x%08x\n", r->name, (unsigned long)r->pa, (u32)v);
        }
    }
    /* 2. the crash buffer of fw0 */
    if (a->crash_pa) {
        u32 want = a->crash_bytes ? a->crash_bytes : GPU_CRASH_MAX;

        want = (want + 7u) & ~7u;
        if (want > GPU_CRASH_MAX)
            want = GPU_CRASH_MAX;
        if ((a->crash_pa & 7) || !io->readable(io->ctx, a->crash_pa, want)) {
            add(&o, "hwprobe gpu crash 0x%lx: not aligned or not EL2-readable, skipped\n", (unsigned long)a->crash_pa);
        } else if (gpu_copy(&m, a->crash_pa, scratch, want) != 0) {
            (void)gpu_stop(&o, &m, "crash");
            return finish(&o);
        } else {
            size_t n = want;

            if (o.len + 4096 < cap) { /* the sink writes into what is left of the reply */
                agx_dsink_init(&sk, buf + o.len, cap - o.len);
                if (agx_crash_word(scratch, n, 0) != AGX_CRASH_CLHE)
                    n = 0x40;
                agx_diag_crash(&sk, "fw0", a->crash_pa, scratch, n);
                o.len += sk.len;
                if (want < 0x8000)
                    add(&o, "hwprobe gpu crash: first 0x%x of 0x8000 bytes read\n", want);
            } else {
                add(&o, "hwprobe gpu crash: reply full, not printed\n");
            }
        }
    }
    /* 3. the event ring tail */
    if (a->ring_hdr && a->ring_data) {
        struct agx_diag_ringv rv = {0};
        struct gpu_ringctx rctx = {&m, a->ring_data};
        u32 hdr[3 * 8];
        u32 n = a->n ? a->n : AGX_DIAG_RING_N;

        if (!a->slots || (a->ring_hdr & 7) || (a->ring_data & 7) || !io->readable(io->ctx, a->ring_hdr, 0x30) ||
            !io->readable(io->ctx, a->ring_data, (u64)a->slots * AGX_DIAG_ENTRY)) {
            add(&o, "hwprobe gpu ring: hdr 0x%lx data 0x%lx slots %u: bad arguments or not EL2-readable, skipped\n", (unsigned long)a->ring_hdr, (unsigned long)a->ring_data, (u32)a->slots);
        } else if (gpu_copy(&m, a->ring_hdr, (u8 *)hdr, sizeof hdr > 0x30 ? 0x30 : sizeof hdr) != 0) {
            (void)gpu_stop(&o, &m, "ring_hdr");
            return finish(&o);
        } else if (o.len + 4096 < cap) {
            rv.slots = a->slots;
            rv.rd = hdr[0];
            rv.wr = hdr[8];
            rv.fetch = gpu_ring_fetch;
            rv.ctx = &rctx;
            agx_dsink_init(&sk, buf + o.len, cap - o.len);
            agx_diag_ring_view(&sk, "ev0", &rv, n);
            o.len += sk.len;
            if (gpu_stop(&o, &m, "ring_data"))
                return finish(&o);
        } else {
            add(&o, "hwprobe gpu ring: reply full, not printed\n");
        }
    }
    /* 4. the recovery handshake words */
    if (a->rec_pa) {
        u8 w[0x40];
        u64 base = a->rec_pa + 0x4ad0;

        if ((a->rec_pa & 7) || !io->readable(io->ctx, base & ~0xfffULL, 0x2000)) {
            add(&o, "hwprobe gpu rec 0x%lx: not aligned or not EL2-readable, skipped\n", (unsigned long)a->rec_pa);
        } else if (gpu_copy(&m, base, w, sizeof w) != 0) {
            (void)gpu_stop(&o, &m, "rec");
            return finish(&o);
        } else {
            u64 cnt;
            u32 st, host, prog;

            memcpy(&cnt, w, 8);
            memcpy(&st, w + 0x10, 4);
            memcpy(&host, w + 0x20, 4);
            memcpy(&prog, w + 0x30, 4);
            add(&o, "hwprobe gpu rec 0x%lx count=0x%lx state=0x%x host=0x%x prog=0x%x\n", (unsigned long)a->rec_pa, (unsigned long)cnt, st, host, prog);
        }
    }
    add(&o, "hwprobe gpu: done\n");
    return finish(&o);
}
