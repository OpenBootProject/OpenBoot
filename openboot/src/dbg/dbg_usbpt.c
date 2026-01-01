/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
#include "dbg/dbg_usbpt.h"
#include "dbg/dbg_util.h"
#include <stdarg.h>

#define MAX_PORTSC 32u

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

static u32 ports_of(const struct el2_usbpt_stat *st)
{
    u32 m = 0;

    for (u32 i = 0; i < USBPT_MAX_PORTS; i++)
        if (st->base[i])
            m |= 1u << i;
    return m;
}

size_t dbg_usbpt_format(const struct el2_usbpt_stat *st, char *buf, size_t cap)
{
    struct out o = {buf, cap, 0};
    u32 ports = ports_of(st), nv = st->vcpus < EL2_USBPT_VCPUS ? st->vcpus : EL2_USBPT_VCPUS;

    if (cap == 0)
        return 0;
    add(&o, "usbpt: ports=0x%x l1=0x%lx l2=%u holes=%u ranges=%u\n", ports, (unsigned long)st->l1_pa, st->l2_pages, st->holes, st->ranges);
    for (u32 i = 0; i < USBPT_MAX_PORTS; i++)
        if (ports & (1u << i))
            add(&o, "usbpt: drd%u intid %u vec 0x%x hid %s cca %u fwd=%u eoi=%u enabled=%u\n", i, st->intid[i], st->vec[i],
                st->hid ? "PNP0D15" : "PNP0D10", st->cca ? 1u : 0u, st->fwd[i], st->eoi[i], (st->enabled >> i) & 1u);
    if (st->fwd[USBPT_PORT_OTHER] || st->eoi[USBPT_PORT_OTHER]) /* rows that are no USB port (the native ANS completion line) */
        add(&o, "usbpt: other-rows fwd=%u eoi=%u\n", st->fwd[USBPT_PORT_OTHER], st->eoi[USBPT_PORT_OTHER]);
    add(&o, "usbpt: fwd_by_vcpu");
    for (u32 v = 0; v < nv; v++)
        add(&o, " %u=%u", v, st->fwd_vcpu[v]);
    add(&o, "\n");
    add(&o, "usbpt: foreign=%u dart_touch=%u\n", st->foreign, st->dart_touch);
    add(&o, "usbpt: phykick");
    for (u32 i = 0; i < USBPT_MAX_PORTS; i++)
        if (ports & (1u << i))
            add(&o, " drd%u=%u (dropped %u)", i, st->kick[i], st->kick_cancel[i]);
    add(&o, "\n");
    return finish(&o);
}

size_t dbg_usbpt_format_regs(const struct el2_usbpt_stat *st, dbg_usbpt_rd32 rd, void *ctx, char *buf, size_t cap)
{
    struct out o = {buf, cap, 0};

    if (cap == 0)
        return 0;
    for (u32 i = 0; i < USBPT_MAX_PORTS; i++) {
        u64 base = st->base[i], op, rt, a = 0;
        u32 caplen, hcs1, rtsoff, v, lo, hi, nports;

#define RD(addr, dst)                  \
    do {                               \
        a = (addr);                    \
        if (rd(ctx, a, &(dst)))        \
            goto fault;                \
    } while (0)
        if (!base)
            continue;
        add(&o, "usbpt: drd%u", i);
        RD(base, caplen);
        RD(base + 4, hcs1);
        RD(base + 0x18, rtsoff);
        op = base + (caplen & 0xff);
        rt = base + (rtsoff & ~0x1fu);
        nports = hcs1 >> 24;
        if (nports > MAX_PORTSC)
            nports = MAX_PORTSC;
        RD(op, v);
        add(&o, " usbcmd=0x%x", v);
        RD(op + 4, v);
        add(&o, " usbsts=0x%x", v);
        RD(op + 0x38, v);
        add(&o, " config=0x%x", v);
        RD(op + 0x30, lo);
        RD(op + 0x34, hi);
        add(&o, " dcbaap=0x%lx", ((unsigned long)hi << 32) | lo);
        RD(rt + 0x38, lo);
        RD(rt + 0x3c, hi);
        add(&o, " erdp0=0x%lx", ((unsigned long)hi << 32) | lo);
        for (u32 k = 1; k <= nports; k++) {
            RD(op + 0x400 + 0x10 * (k - 1), v);
            add(&o, " portsc%u=0x%x", k, v);
        }
        add(&o, "\n");
        continue;
    fault:
        add(&o, " <fault 0x%lx>\n", (unsigned long)a);
#undef RD
    }
    return finish(&o);
}

size_t dbg_usbpt_format_dart(const struct el2_usbpt_stat *st, dbg_usbpt_rd32 rd, void *ctx, char *buf, size_t cap)
{
    static const u32 reg[] = {0x1000, 0x1004, 0x1400, 0x1404, 0xc00};
    struct out o = {buf, cap, 0};

    if (cap == 0)
        return 0;
    for (u32 i = 0; i < USBPT_MAX_PORTS; i++) {
        u64 a = 0;
        u32 v[5], w, lo, hi;

#define RD(addr, dst)                  \
    do {                               \
        a = (addr);                    \
        if (rd(ctx, a, &(dst)))        \
            goto fault;                \
    } while (0)
        if (!st->base[i])
            continue;
        for (u32 n = 0; n < 2; n++) {
            u64 d = st->dart[i][n];

            if (!d)
                continue;
            add(&o, "usbpt: drd%u dart%u 0x%lx", i, n, (unsigned long)d);
            for (u32 k = 0; k < 5; k++)
                RD(d + reg[k], v[k]);
            add(&o, " tcr=0x%x/0x%x ttbr=0x%x/0x%x en=0x%x rec=", v[0], v[1], v[2], v[3], v[4]);
            for (u32 off = 0x8004; off <= 0x802c; off += 4) {
                RD(d + off, w);
                add(&o, "%s0x%x", off == 0x8004 ? "" : ",", w);
            }
            add(&o, "\n");
        }
        add(&o, "usbpt: drd%u dwc3", i);
        RD(st->base[i] + 0xc118, w);
        add(&o, " gsts=0x%x", w);
        RD(st->base[i] + 0xc130, lo);
        RD(st->base[i] + 0xc134, hi);
        add(&o, " buserr=0x%lx\n", ((unsigned long)hi << 32) | lo);
        continue;
    fault:
        add(&o, " <fault 0x%lx>\n", (unsigned long)a);
#undef RD
    }
    return finish(&o);
}
