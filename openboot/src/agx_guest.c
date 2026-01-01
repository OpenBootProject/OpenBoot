/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* AGX_GUEST launch gate (agx_guest.h). Pure: no memory functions at all. */

#include "agx_guest.h"

static bool wraps(const struct agx_gate_range *r)
{
    return r->base + r->size < r->base;
}

/* a zero size is absent; both ranges are checked non-wrapping by the caller */
static bool overlaps(const struct agx_gate_range *a, const struct agx_gate_range *b)
{
    return a->size && b->size && a->base < b->base + b->size && b->base < a->base + a->size;
}

/* b lies inside a (b non-empty) */
static bool inside(const struct agx_gate_range *a, const struct agx_gate_range *b)
{
    return b->base >= a->base && b->base + b->size <= a->base + a->size;
}

static int finish(struct agx_gate_out *o, int verdict, const char *rule)
{
    o->verdict = verdict;
    o->rule = rule;
    return verdict;
}

int agx_guest_gate(const struct agx_gate_in *in, struct agx_gate_out *out)
{
    if (!out)
        return AGX_GATE_BAD_INPUT;
    out->a = out->b = (struct agx_gate_range){0, 0, 0};
    out->node_missing = 0;
    if (!in || (in->nregion && !in->region) || (in->nhidden && !in->hidden) || (in->ncarve && !in->carve))
        return finish(out, AGX_GATE_BAD_INPUT, "input");

    /* rule 1 */
    if (in->fw_boot_attempted)
        return finish(out, AGX_GATE_R1_FWBOOT, "fw-boot");

    /* rule 2 */
    if ((in->node_flags & AGX_GATE_NODE_ALL) != AGX_GATE_NODE_ALL) {
        out->node_missing = AGX_GATE_NODE_ALL & ~in->node_flags;
        return finish(out, AGX_GATE_R2_NODE, "node");
    }

    /* rule 3: wrapping inputs first (a wrap would make every overlap test below meaningless), then the overlaps */
    if (wraps(&in->window)) {
        out->a = in->window;
        return finish(out, AGX_GATE_R3_RANGE, "range");
    }
    for (u32 i = 0; i < in->nregion; i++)
        if (wraps(&in->region[i])) {
            out->a = in->region[i];
            return finish(out, AGX_GATE_R3_RANGE, "range");
        }
    for (u32 j = 0; j < in->nhidden; j++)
        if (wraps(&in->hidden[j])) {
            out->a = in->hidden[j];
            return finish(out, AGX_GATE_R3_RANGE, "range");
        }
    for (u32 j = 0; j < in->nhidden; j++) {
        if (overlaps(&in->window, &in->hidden[j])) {
            out->a = in->window;
            out->b = in->hidden[j];
            return finish(out, AGX_GATE_R3_OVERLAP, "overlap");
        }
        for (u32 i = 0; i < in->nregion; i++)
            if (overlaps(&in->region[i], &in->hidden[j])) {
                out->a = in->region[i];
                out->b = in->hidden[j];
                return finish(out, AGX_GATE_R3_OVERLAP, "overlap");
            }
    }

    /* rule 4: the carve-out entries (wrap of a carve entry: refused as a partial claim, it cannot be inside anything) */
    for (u32 k = 0; k < in->ncarve; k++) {
        const struct agx_gate_range *c = &in->carve[k];

        if (!c->size)
            continue;
        for (u32 i = 0; i < in->nregion; i++) {
            const struct agx_gate_range *r = &in->region[i];

            if (!r->size)
                continue;
            if (wraps(c) || (overlaps(r, c) && !inside(r, c))) {
                out->a = *r;
                out->b = *c;
                return finish(out, AGX_GATE_R4_PARTIAL, "partial");
            }
        }
    }

    /* rule 5 */
    if (in->power == AGX_GATE_PWR_NOT_RUN)
        return finish(out, AGX_GATE_NEED_POWER, "");
    if (in->power != AGX_GATE_PWR_OK)
        return finish(out, AGX_GATE_R5_POWER, "power");

    /* rule 6 */
    if (in->disk_write && !in->disk_ok)
        return finish(out, AGX_GATE_R6_DISK, "disk-write");

    return finish(out, AGX_GATE_ALLOW, "");
}

/* ---- text ---- */

struct sbuf {
    char *b;
    u32 cap, n;
};

static void put(struct sbuf *s, const char *t)
{
    for (; *t; t++)
        if (s->n + 1 < s->cap)
            s->b[s->n++] = *t;
}

static void puthex(struct sbuf *s, u64 v)
{
    char t[19];
    u32 n = 0;

    do {
        t[n++] = "0123456789abcdef"[v & 15];
        v >>= 4;
    } while (v);
    put(s, "0x");
    while (n--) {
        char c[2] = {t[n], 0};
        put(s, c);
    }
}

static void putdec(struct sbuf *s, u32 v)
{
    char t[11];
    u32 n = 0;

    do {
        t[n++] = (char)('0' + v % 10);
        v /= 10;
    } while (v);
    while (n--) {
        char c[2] = {t[n], 0};
        put(s, c);
    }
}

static const char *nm(const char *s)
{
    return s ? s : "?";
}

static void put_range(struct sbuf *s, const struct agx_gate_range *r)
{
    put(s, nm(r->name));
    put(s, " ");
    puthex(s, r->base);
    put(s, "+");
    puthex(s, r->size);
}

static void line_range(struct sbuf *s, const char *kind, const struct agx_gate_range *r)
{
    put(s, "agx guest gate: in ");
    put(s, kind);
    put(s, " ");
    put_range(s, r);
    put(s, "\n");
}

static const char *power_word(int p)
{
    return p == AGX_GATE_PWR_NOT_RUN ? "not-run" : p == AGX_GATE_PWR_OK ? "on" : "failed";
}

static void put_node_missing(struct sbuf *s, u32 m)
{
    bool first = true;
    static const struct {
        u32 bit;
        const char *name;
    } t[] = {{AGX_GATE_NODE_EL1, "not-an-EL1-launch"},
             {AGX_GATE_NODE_RECORD, "no-AGX-record"},
             {AGX_GATE_NODE_VGIC_IPA, "vGIC-window-not-at-0x1F000000000"},
             {AGX_GATE_NODE_INTIDS, "forwarder-INTID-outside-vGIC-SPIs"}};

    for (u32 i = 0; i < 4; i++)
        if (m & t[i].bit) {
            if (!first)
                put(s, ",");
            put(s, t[i].name);
            first = false;
        }
}

/* The verdict line into s (at most ~400 bytes: three ranges are never printed, at most two). */
static void verdict_line(struct sbuf *s, const struct agx_gate_in *in, const struct agx_gate_out *out)
{
    put(s, "agx guest gate: ");
    if (!out) {
        put(s, "REFUSED: input: no verdict\n");
    } else if (out->verdict == AGX_GATE_ALLOW) {
        put(s, "ALLOW regions=");
        putdec(s, in ? in->nregion : 0);
        put(s, " hidden=");
        putdec(s, in ? in->nhidden : 0);
        put(s, " carve=");
        putdec(s, in ? in->ncarve : 0);
        put(s, " power=on disk_write=");
        putdec(s, in ? in->disk_write : 0);
        put(s, in && in->disk_write ? " (maintainer switch AGX_GUEST_DISK_OK set)\n" : "\n");
    } else if (out->verdict == AGX_GATE_NEED_POWER) {
        put(s, "pending power step\n");
    } else {
        put(s, "REFUSED: ");
        put(s, nm(out->rule));
        put(s, ": ");
        switch (out->verdict) {
            case AGX_GATE_R1_FWBOOT:
                put(s, "agxfw boot ran in this boot, the monitor owns the GPU; reset first");
                break;
            case AGX_GATE_R2_NODE:
                put(s, "GPU node prerequisites missing: ");
                put_node_missing(s, out->node_missing);
                break;
            case AGX_GATE_R3_OVERLAP:
                put_range(s, &out->a);
                put(s, " overlaps ");
                put_range(s, &out->b);
                put(s, " (hidden or protected by stage 2)");
                break;
            case AGX_GATE_R3_RANGE:
                put_range(s, &out->a);
                put(s, " wraps past 2^64");
                break;
            case AGX_GATE_R4_PARTIAL:
                put_range(s, &out->a);
                put(s, " claims only part of carve-out ");
                put_range(s, &out->b);
                break;
            case AGX_GATE_R5_POWER:
                put(s, "the GFX power step failed (agxpwr end ");
                putdec(s, in ? in->power_end : 0);
                put(s, ")");
                break;
            case AGX_GATE_R6_DISK:
                put(s, "the image can write to the disk and the GPU has no IOMMU; build with AGX_GUEST_DISK_OK=1 only on the maintainer's decision");
                break;
            default:
                put(s, "bad input");
                break;
        }
        put(s, "\n");
    }
}

#define VERDICT_ROOM 512u

u32 agx_guest_gate_format(const struct agx_gate_in *in, const struct agx_gate_out *out, char *buf, u32 cap)
{
    char vtmp[VERDICT_ROOM];
    struct sbuf v = {vtmp, sizeof vtmp, 0};
    struct sbuf s = {buf, cap, 0};
    u32 cut = 0;

    if (!buf || !cap)
        return 0;
    buf[0] = 0;
    verdict_line(&v, in, out);
    vtmp[v.n] = 0;
    /* the input lines go first but never at the verdict's expense: when the room runs out they stop (and are counted), the verdict always fits */
    if (cap > v.n + 80u)
        s.cap = cap - v.n - 80u;
    else
        s.cap = 1;
    if (in && out && out->verdict != AGX_GATE_BAD_INPUT && s.cap > 1) {
        struct sbuf *p = &s;
        u32 before;

#define LINE(stmt)                          \
    do {                                    \
        before = p->n;                      \
        stmt;                               \
        if (p->n + 1 >= p->cap) {           \
            p->n = before;                  \
            cut++;                          \
        }                                   \
    } while (0)
        LINE(put(p, "agx guest gate: in fwboot="); putdec(p, in->fw_boot_attempted); put(p, " node="); puthex(p, in->node_flags);
             put(p, " power="); put(p, power_word(in->power)); put(p, " disk_write="); putdec(p, in->disk_write);
             put(p, " disk_ok="); putdec(p, in->disk_ok); put(p, "\n"));
        LINE(line_range(p, "window", &in->window));
        for (u32 i = 0; in->region && i < in->nregion; i++)
            LINE(line_range(p, "region", &in->region[i]));
        for (u32 i = 0; in->hidden && i < in->nhidden; i++)
            LINE(line_range(p, "hidden", &in->hidden[i]));
        for (u32 i = 0; in->carve && i < in->ncarve; i++)
            LINE(line_range(p, "carve", &in->carve[i]));
#undef LINE
    }
    s.cap = cap;
    if (cut) {
        put(&s, "agx guest gate: in ");
        putdec(&s, cut);
        put(&s, " more input lines cut (reply room)\n");
    }
    put(&s, vtmp);
    buf[s.n] = 0;
    return s.n;
}

/* ---- gap 3 ---- */

bool agx_guest_usb_empty_offers_gpu(bool guest)
{
    return guest;
}

void agx_guest_take_plan(const struct agx_take_in *in, struct agx_take_out *out)
{
    out->who = AGX_TAKE_NOBODY;
    out->aic_reads = 0;
    if (!in)
        return;
    if (!in->usbpt_compiled) {
        /* the GPU-only take of el2_guest_irq: one read when the table is installed */
        if (in->gpu_table) {
            out->aic_reads = 1;
            out->who = in->owner == AGX_OWNER_GPU ? AGX_TAKE_GPU : AGX_TAKE_NOBODY;
        }
        return;
    }
    if (!in->usb_empty) {
        /* the USB take reads once and offers a foreign event to the GPU rows */
        out->aic_reads = 1;
        if (in->owner == AGX_OWNER_USB)
            out->who = AGX_TAKE_USB;
        else if (in->owner == AGX_OWNER_GPU && in->gpu_table)
            out->who = AGX_TAKE_GPU;
        return;
    }
    /* an empty USB table: today the take returns before any read; with the flag it falls through to the GPU take */
    if (agx_guest_usb_empty_offers_gpu(in->guest) && in->gpu_table) {
        out->aic_reads = 1;
        out->who = in->owner == AGX_OWNER_GPU ? AGX_TAKE_GPU : AGX_TAKE_NOBODY;
    }
}

/* ---- stage-2 self-check ---- */

int agx_guest_s2_selfcheck(const struct agx_gate_range *r, u32 n, agx_s2_mapped_fn mapped, void *ctx, u64 *ipa)
{
    if (ipa)
        *ipa = 0;
    if ((n && !r) || !mapped)
        return -1;
    for (u32 i = 0; i < n; i++) {
        u64 lo, hi;

        if (!r[i].size)
            continue;
        if (wraps(&r[i])) {
            if (ipa)
                *ipa = r[i].base;
            return -1;
        }
        lo = r[i].base & ~0xfffull;
        hi = r[i].base + r[i].size;
        for (u64 p = lo; p < hi; p += 0x1000ull) {
            if (mapped(ctx, p)) {
                if (ipa)
                    *ipa = p;
                return (int)i + 1;
            }
            if (p + 0x1000ull < p)
                break; /* the last page of the address space */
        }
    }
    return 0;
}

/* ---- the guest reset policy (agx_guest.h) ---- */
int agx_guest_reset_decide(int req, bool guest_owns_gpu)
{
    if (!guest_owns_gpu)
        return AGX_GRESET_ACT_UNCHANGED;
    switch (req) {
        case AGX_GRESET_REQ_RESET:
            return AGX_GRESET_ACT_MACHINE_RESET;
        case AGX_GRESET_REQ_OFF:
            return AGX_GRESET_ACT_OFF_PARK;
        case AGX_GRESET_REQ_RESET2:
            return AGX_GRESET_ACT_RESET2_REFUSED;
        default:
            return AGX_GRESET_ACT_UNCHANGED;
    }
}

const char *agx_guest_reset_line(int act)
{
    switch (act) {
        case AGX_GRESET_ACT_MACHINE_RESET:
            return "agx guest reset: SYSTEM_RESET while the guest owns the GPU: resetting the whole machine (never a warm guest restart)\n";
        case AGX_GRESET_ACT_OFF_PARK:
            return "agx guest reset: SYSTEM_OFF while the guest owns the GPU: there is no power-off primitive, resetting the whole machine instead (the GPU is reset, the guest is not restarted, the machine returns to the OpenBoot hold)\n";
        case AGX_GRESET_ACT_RESET2_REFUSED:
            return "agx guest reset: SYSTEM_RESET2 while the guest owns the GPU: NOT_SUPPORTED as always, the guest keeps running and decides; nothing restarts\n";
        default:
            return "";
    }
}
