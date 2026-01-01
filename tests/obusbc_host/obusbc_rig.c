// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "obusbc_rig.h"

#define DCTL 0xc704u
#define DCTL_CSFTRST (1u << 30)

static struct rig_reg *find(struct rig *r, enum obusbc_win w, u32 off)
{
    for (u32 i = 0; i < r->nreg; i++)
        if (r->reg[i].win == w && r->reg[i].off == off)
            return &r->reg[i];
    if (r->nreg == RIG_REGS) {
        fprintf(stderr, "obusbc_rig: more than %u registers\n", RIG_REGS);
        exit(2);
    }
    r->reg[r->nreg] = (struct rig_reg){w, off, 0};
    return &r->reg[r->nreg++];
}

static void note(struct rig *r, enum rig_kind k, enum obusbc_win w, u32 off, u32 val)
{
    if (w == OBUSBC_W_DWC3 && off < OBUSBC_DWC3_GLOBAL_BASE)
        r->xhci_hits++;
    if (k == RIG_WR)
        r->nwr++;
    if (r->nlog < RIG_LOG)
        r->log[r->nlog++] = (struct rig_op){k, w, off, val};
}

static u32 rd32(void *ctx, enum obusbc_win w, u32 off)
{
    struct rig *r = ctx;
    u32 v = find(r, w, off)->val;
    if (r->stuck && r->stuck_win == w && r->stuck_off == off)
        v |= r->stuck_mask;
    note(r, RIG_RD, w, off, v);
    return v;
}

static void wr32(void *ctx, enum obusbc_win w, u32 off, u32 v)
{
    struct rig *r = ctx;
    note(r, RIG_WR, w, off, v);
    find(r, w, off)->val = (w == OBUSBC_W_DWC3 && off == DCTL) ? v & ~DCTL_CSFTRST : v;
}

static void delay_us(void *ctx, u32 us)
{
    ((struct rig *)ctx)->delay_us += us;
}

void rig_init(struct rig *r)
{
    memset(r, 0, sizeof *r);
}

struct obusbc_os rig_os(struct rig *r)
{
    return (struct obusbc_os){.ctx = r, .rd32 = rd32, .wr32 = wr32, .delay_us = delay_us};
}

u32 rig_peek(const struct rig *r, enum obusbc_win w, u32 off)
{
    return find((struct rig *)r, w, off)->val;
}

void rig_poke(struct rig *r, enum obusbc_win w, u32 off, u32 val)
{
    find(r, w, off)->val = val;
}

void rig_stick(struct rig *r, enum obusbc_win w, u32 off, u32 mask)
{
    r->stuck = 1;
    r->stuck_win = w;
    r->stuck_off = off;
    r->stuck_mask = mask;
}

int rig_same_regs(const struct rig *a, const struct rig *b)
{
    for (u32 i = 0; i < a->nreg; i++)
        if (rig_peek(b, a->reg[i].win, a->reg[i].off) != a->reg[i].val)
            return 0;
    for (u32 i = 0; i < b->nreg; i++)
        if (rig_peek(a, b->reg[i].win, b->reg[i].off) != b->reg[i].val)
            return 0;
    return 1;
}
