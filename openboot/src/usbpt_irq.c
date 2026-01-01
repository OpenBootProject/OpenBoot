/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* AIC-to-vGIC forwarder table (usbpt_irq.h). Pure: no memory functions at all. */

#include "usbpt_irq.h"

bool usbpt_aic_enable_word(u32 cfg, u32 *out)
{
    if (cfg & USBPT_AIC_CONFIG_ENABLE)
        return false;
    *out = cfg | USBPT_AIC_CONFIG_ENABLE;
    return true;
}

void usbpt_irq_init(struct usbpt_irq_table *t)
{
    t->n = 0;
    t->automask = 1; /* Gate P1 run 3 (UP3): reading the AIC event register acks and masks the vector */
    for (u32 i = 0; i < USBPT_ROWS; i++)
        t->row[i].used = 0;
}

const struct usbpt_irq_row *usbpt_irq_by_vector(const struct usbpt_irq_table *t, u32 vector)
{
    for (u32 i = 0; i < t->n; i++)
        if (t->row[i].vector == vector)
            return &t->row[i];
    return 0;
}

const struct usbpt_irq_row *usbpt_irq_by_intid(const struct usbpt_irq_table *t, u32 intid)
{
    for (u32 i = 0; i < t->n; i++)
        if (t->row[i].intid == intid)
            return &t->row[i];
    return 0;
}

const struct usbpt_irq_row *usbpt_irq_by_model_vector(const struct usbpt_irq_table *t, u32 spi_vector_base, u32 model_vector)
{
    if (model_vector < spi_vector_base)
        return 0;
    u64 intid = (u64)(model_vector - spi_vector_base) + 32;
    return intid > USBPT_INTID_MAX ? 0 : usbpt_irq_by_intid(t, (u32)intid);
}

int usbpt_irq_add(struct usbpt_irq_table *t, u32 vector, u32 intid, u8 trigger, u8 owner, u8 port)
{
    if (t->n >= USBPT_ROWS)
        return -1;
    if (usbpt_irq_by_vector(t, vector) || usbpt_irq_by_intid(t, intid))
        return -2;
    if (intid < USBPT_INTID_MIN || intid > USBPT_INTID_MAX || trigger > USBPT_TRIG_EDGE)
        return -3;
    struct usbpt_irq_row *r = &t->row[t->n++];
    r->vector = vector;
    r->intid = intid;
    r->trigger = trigger;
    r->owner = owner;
    r->port = port;
    r->used = 1;
    return 0;
}

enum usbpt_ev usbpt_event_classify(const struct usbpt_irq_table *t, u32 event, u32 irqs_per_die, const struct usbpt_irq_row **row)
{
    if (event == 0 || ((event >> USBPT_EV_TYPE_SHIFT) & 0xff) != USBPT_EV_TYPE_HW)
        return USBPT_EV_NONE;
    u32 vector = (event >> USBPT_EV_DIE_SHIFT) * irqs_per_die + (event & 0xffff);
    *row = usbpt_irq_by_vector(t, vector);
    return *row ? USBPT_EV_ROW : USBPT_EV_FOREIGN;
}

u32 usbpt_take_actions(const struct usbpt_irq_table *t, const struct usbpt_irq_row *row)
{
    return USBPT_ACT_RAISE | (t->automask ? 0 : USBPT_ACT_MASK_SET);
}

int usbpt_eoi_plan(const struct usbpt_irq_row *row, struct usbpt_step steps[2])
{
    int n = 0;
    if (row->trigger == USBPT_TRIG_LEVEL) {
        steps[n].op = USBPT_STEP_LINE0;
        steps[n++].arg = row->intid;
    }
    steps[n].op = USBPT_STEP_MASK_CLR;
    steps[n++].arg = row->vector;
    return n;
}

bool usbpt_lr_eoi(const struct usbpt_irq_table *t, u64 lr, bool elrsr_bit, const struct usbpt_irq_row **row)
{
    if (lr == 0 || (lr & USBPT_LR_HW))
        return false;
    *row = usbpt_irq_by_intid(t, (u32)lr);
    if (!*row)
        return false;
    return elrsr_bit || (lr >> USBPT_LR_STATE_SHIFT) == 0;
}
