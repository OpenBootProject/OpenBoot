/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* AGX forwarder rows (agx_irqfwd.h). Pure: no memory functions at all. */

#include "agx_irqfwd.h"

#define AGX_FWD_INTID_MIN 140u /* D-7 */
#ifdef AGX_GUEST_FW1_IRQ
#define AGX_FWD_INTID_MAX 147u /* 143 is 450's; 144..147 the gfx1-asc rows */
#else
#define AGX_FWD_INTID_MAX 143u
#endif

static bool vector_allowed(u32 v)
{
    /* AIC vectors, all [PROVEN] from the ADT:
     *  sgx `interrupts` = 2448,2449,2450,2451,450,2806,2463,2465 (ioreg:12295/12300/12280 via recon-el2-gpu.md:33
     * ): 450 = idx 4, 2463 = idx 6 (MCW), 2465 = idx 7 (SAPT).
     *  gfx-asc `interrupts` = 2798,2797,2800,2799 (ioreg:12325 via recon-el2-gpu.md:42): 2800 = outbox not empty (observation
     * ).
     * Never forwarded (design 8.2): 2448..2451 (sgx, not in the forwarded set), 2798/2799 (gfx-asc, not in the forwarded set),
     * 2806 (invalid: interrupts-valid 0xdf clears idx 5, ioreg:12284 [PROVEN]), 2797 (storms, openboot-windows-drivers/drivers/gpu/agxkmd/README.md:103 [PROVEN]). */
#ifdef AGX_GUEST_FW1_IRQ
    /* gfx1-asc `interrupts` = 2802,2801,2804,2803 (the role-1 mailbox; /arm-io/gfx1-asc of the T6050 ADT, INVENTORY 1b): task H gap 4, roles UNKNOWN */
    if (v >= AGX_FWD_FW1_VECTOR_FIRST && v < AGX_FWD_FW1_VECTOR_FIRST + AGX_FWD_FW1_ROWS)
        return true;
#endif
    return v == 2800 || v == 2463 || v == 2465 || v == 450;
}

void agx_fwd_init(struct agx_fwd_table *t)
{
    t->n = 0;
    t->latched = 0;
    for (u32 i = 0; i < AGX_FWD_ROWS; i++)
        t->row[i].used = 0;
}

const struct agx_fwd_row *agx_fwd_by_vector(const struct agx_fwd_table *t, u32 vector)
{
    for (u32 i = 0; i < t->n; i++)
        if (t->row[i].vector == vector)
            return &t->row[i];
    return 0;
}

const struct agx_fwd_row *agx_fwd_by_intid(const struct agx_fwd_table *t, u32 intid)
{
    for (u32 i = 0; i < t->n; i++)
        if (t->row[i].intid == intid)
            return &t->row[i];
    return 0;
}

const struct agx_fwd_row *agx_fwd_by_model_vector(const struct agx_fwd_table *t, u32 spi_vector_base, u32 model_vector)
{
    if (model_vector < spi_vector_base)
        return 0;
    u64 intid = (u64)(model_vector - spi_vector_base) + 32;
    return intid > AGX_FWD_INTID_MAX ? 0 : agx_fwd_by_intid(t, (u32)intid);
}

int agx_fwd_add(struct agx_fwd_table *t, u32 vector, u32 intid, u8 trigger, u8 port)
{
    if (!t)
        return -3;
    if (t->n >= AGX_FWD_ROWS)
        return -1;
    for (u32 i = 0; i < t->n; i++)
        if (t->row[i].vector == vector || t->row[i].intid == intid)
            return -2;
    if (!vector_allowed(vector) || intid < AGX_FWD_INTID_MIN || intid > AGX_FWD_INTID_MAX ||
        (trigger != AGX_FWD_TRIG_LEVEL && trigger != AGX_FWD_TRIG_LATCH))
        return -3;
    struct agx_fwd_row *r = &t->row[t->n++];
    r->vector = vector;
    r->intid = intid;
    r->trigger = trigger;
    r->owner = AGX_FWD_OWN_AGX;
    r->port = port;
    r->used = 1;
    return 0;
}

int agx_fwd_default_rows(struct agx_fwd_table *t, bool with_450)
{
    /* Every T6050 AIC vector is level-triggered [PROVEN per README:96-97], hence LEVEL
     * rows; the SAPT row is LATCH by D 25.3 [PROVEN negative], see agx_irqfwd.h. */
    int rc = agx_fwd_add(t, 2800, 140, AGX_FWD_TRIG_LEVEL, 0);
    if (!rc)
        rc = agx_fwd_add(t, 2463, 141, AGX_FWD_TRIG_LEVEL, 1);
    if (!rc)
        rc = agx_fwd_add(t, 2465, 142, AGX_FWD_TRIG_LATCH, 2); /* SAPT, D-12 */
    if (!rc && with_450)
        rc = agx_fwd_add(t, 450, 143, AGX_FWD_TRIG_LEVEL, 3);
#ifdef AGX_GUEST_FW1_IRQ
    /* gfx1-asc: 2801..2804 -> 144..147, level (every T6050 AIC vector is), after the three proven rows so their order does not move */
    for (u32 i = 0; !rc && i < AGX_FWD_FW1_ROWS; i++)
        rc = agx_fwd_add(t, AGX_FWD_FW1_VECTOR_FIRST + i, AGX_FWD_FW1_INTID_FIRST + i, AGX_FWD_TRIG_LEVEL, (u8)(4 + i));
#endif
    return rc;
}

enum agx_ev agx_fwd_event_classify(const struct agx_fwd_table *t, u32 event, u32 irqs_per_die, const struct agx_fwd_row **row)
{
    if (event == 0 || ((event >> USBPT_EV_TYPE_SHIFT) & 0xff) != USBPT_EV_TYPE_HW)
        return AGX_EV_NONE;
    u32 vector = (event >> USBPT_EV_DIE_SHIFT) * irqs_per_die + (event & 0xffff);
    *row = agx_fwd_by_vector(t, vector);
    return *row ? AGX_EV_ROW : AGX_EV_FOREIGN;
}

int agx_fwd_eoi_plan(struct agx_fwd_table *t, const struct agx_fwd_row *row, struct agx_fwd_step steps[2])
{
    if (!t || !row)
        return -1;
    /* equality search: no relational compare of pointers to different objects, no interior pointers */
    u32 i;
    for (i = 0; i < t->n; i++)
        if (row == &t->row[i])
            break;
    if (i == t->n)
        return -1;
    steps[0].op = AGX_FWD_STEP_LINE0;
    steps[0].arg = row->intid;
    if (row->trigger == AGX_FWD_TRIG_LATCH) {
        t->latched++;
        return 1;
    }
    steps[1].op = AGX_FWD_STEP_MASK_CLR;
    steps[1].arg = row->vector;
    return 2;
}

bool agx_fwd_lr_eoi(const struct agx_fwd_table *t, u64 lr, bool elrsr_bit, const struct agx_fwd_row **row)
{
    if (lr == 0 || (lr & USBPT_LR_HW))
        return false;
    *row = agx_fwd_by_intid(t, (u32)lr);
    if (!*row)
        return false;
    return elrsr_bit || (lr >> USBPT_LR_STATE_SHIFT) == 0;
}
