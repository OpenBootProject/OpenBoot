// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* See fake_aic.h. */
#include "fake_aic.h"
#include "aic.h"
#include "el2_vcpu.h"
#include "el2_vgic.h"
#include <string.h>

#define MAX_REC 64
#define MAX_EV 16

static struct aic fake;
struct aic *aic = &fake;
static struct fake_rec rec[MAX_REC];
static unsigned nrec;
static u32 evq[MAX_EV];
static unsigned evh, evt;
static struct el2_vcpu fake_vcpu;

static void put(enum fake_op op, u32 arg, bool level)
{
    if (nrec < MAX_REC)
        rec[nrec++] = (struct fake_rec){op, arg, level};
}

void fake_aic_reset(void)
{
    memset(&fake, 0, sizeof(fake));
    fake.max_irq = 0x1000;
    memset(rec, 0, sizeof(rec));
    nrec = evh = evt = 0;
    fake_vcpu.idx = 0;
}

void fake_aic_queue(u32 event)
{
    evq[evt++ % MAX_EV] = event;
}

unsigned fake_aic_count(enum fake_op op)
{
    unsigned n = 0;

    for (unsigned i = 0; i < nrec; i++)
        n += rec[i].op == op;
    return n;
}

unsigned fake_aic_nrec(void)
{
    return nrec;
}

const struct fake_rec *fake_aic_rec(unsigned i)
{
    return i < nrec ? &rec[i] : NULL;
}

uint32_t aic_ack(void)
{
    u32 ev = evh < evt ? evq[evh++ % MAX_EV] : 0;

    put(FAKE_ACK, ev, false);
    return ev;
}

void aic_mask_irq(u32 irq)
{
    put(FAKE_MASK, irq, false);
}

void aic_unmask_irq(u32 irq)
{
    put(FAKE_UNMASK, irq, false);
}

void el2_vgic_spi_line_now(u32 intid, bool level)
{
    put(FAKE_LINE, intid, level);
}

void fake_aic_set_vcpu(u32 idx)
{
    fake_vcpu.idx = idx;
}

struct el2_vcpu *el2_this_vcpu(void)
{
    return &fake_vcpu;
}
