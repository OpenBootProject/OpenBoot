// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Host tests of agx_irqfwd: forwarder rows for the AGX AIC lines, with a LATCH row for SAPT (Ruling D-12). */
#include "agx_test.h"
#include "agx_irqfwd.h"

/* 10-line fake AIC: per-vector mask bit and level bit; IACK delivers if level && !mask, then masks (automask). */
struct fake_aic { u8 mask[3000], level[3000]; };
static bool aic_iack(struct fake_aic *a, u32 v)
{
    if (!a->level[v] || a->mask[v])
        return false;
    a->mask[v] = 1;
    return true;
}
/* Apply an EOI plan to the fake AIC and the model's line state. */
static void apply(struct fake_aic *a, const struct agx_fwd_step *s, int n, u32 *line_intid)
{
    for (int i = 0; i < n; i++) {
        if (s[i].op == AGX_FWD_STEP_LINE0)
            *line_intid = 0;
        else if (s[i].op == AGX_FWD_STEP_MASK_CLR)
            a->mask[s[i].arg] = 0;
    }
}

TEST(default_rows_are_2800_2463_2465_with_sapt_latched)
{
    struct agx_fwd_table t;
    agx_fwd_init(&t);
    CHECK_EQ(agx_fwd_default_rows(&t, false), 0);
#ifdef AGX_GUEST_FW1_IRQ
    CHECK_EQ(t.n, 7); /* the three proven rows first, then the four gfx1-asc rows (fw1_rows_...) */
#else
    CHECK_EQ(t.n, 3);
#endif
    const struct agx_fwd_row *r = agx_fwd_by_vector(&t, 2800);
    CHECK(r && r->intid == 140 && r->trigger == AGX_FWD_TRIG_LEVEL && r->port == 0 && r->owner == AGX_FWD_OWN_AGX && r->used);
    r = agx_fwd_by_vector(&t, 2463);
    CHECK(r && r->intid == 141 && r->trigger == AGX_FWD_TRIG_LEVEL && r->port == 1);
    r = agx_fwd_by_vector(&t, 2465);
    CHECK(r && r->intid == 142 && r->trigger == AGX_FWD_TRIG_LATCH && r->port == 2);
    CHECK(agx_fwd_by_vector(&t, 450) == 0);
    CHECK_EQ(t.latched, 0);
}

TEST(level_row_refires_after_eoi_while_the_level_is_high)
{
    static struct fake_aic a;
    struct agx_fwd_table t;
    agx_fwd_init(&t);
    agx_fwd_default_rows(&t, false);
    const struct agx_fwd_row *r = agx_fwd_by_vector(&t, 2800);
    u32 line = 0;
    a.level[2800] = 1;
    CHECK(aic_iack(&a, 2800));
    line = r->intid;
    CHECK(!aic_iack(&a, 2800)); /* automasked while the guest services it */
    struct agx_fwd_step st[2];
    CHECK_EQ(agx_fwd_eoi_plan(&t, r, st), 2);
    CHECK_EQ(st[0].op, AGX_FWD_STEP_LINE0);
    CHECK_EQ(st[0].arg, 140);
    CHECK_EQ(st[1].op, AGX_FWD_STEP_MASK_CLR);
    CHECK_EQ(st[1].arg, 2800);
    apply(&a, st, 2, &line);
    CHECK_EQ(line, 0);
    CHECK(aic_iack(&a, 2800)); /* level still high: delivered again */
    CHECK_EQ(t.latched, 0);
}

TEST(latch_row_is_not_delivered_again_after_eoi)
{
    static struct fake_aic a;
    struct agx_fwd_table t;
    agx_fwd_init(&t);
    agx_fwd_default_rows(&t, false);
    const struct agx_fwd_row *r = agx_fwd_by_vector(&t, 2465);
    u32 line = 0;
    a.level[2465] = 1;
    CHECK(aic_iack(&a, 2465));
    line = r->intid;
    struct agx_fwd_step st[2];
    CHECK_EQ(agx_fwd_eoi_plan(&t, r, st), 1);
    CHECK_EQ(st[0].op, AGX_FWD_STEP_LINE0);
    CHECK_EQ(st[0].arg, 142);
    apply(&a, st, 1, &line);
    CHECK_EQ(line, 0);
    CHECK_EQ(t.latched, 1);
    CHECK(!aic_iack(&a, 2465)); /* still masked: no device-side ack exists, so no MaskClr */
    a.level[2465] = 0;
    a.level[2465] = 1;
    CHECK(!aic_iack(&a, 2465));
}

TEST(duplicate_vector_or_intid_is_refused)
{
    struct agx_fwd_table t;
    agx_fwd_init(&t);
    CHECK_EQ(agx_fwd_add(&t, 2800, 140, AGX_FWD_TRIG_LEVEL, 0), 0);
    CHECK_EQ(agx_fwd_add(&t, 2800, 141, AGX_FWD_TRIG_LEVEL, 1), -2);
    CHECK_EQ(agx_fwd_add(&t, 2463, 140, AGX_FWD_TRIG_LEVEL, 1), -2);
    CHECK_EQ(t.n, 1);
    CHECK_EQ(agx_fwd_default_rows(&t, false), -2); /* 2800/140 already present */
}

TEST(vector_2797_and_others_outside_the_allowlist_are_refused)
{
    struct agx_fwd_table t;
    agx_fwd_init(&t);
    CHECK_EQ(agx_fwd_add(&t, 2797, 140, AGX_FWD_TRIG_LEVEL, 0), -3);
    CHECK_EQ(agx_fwd_add(&t, 2798, 140, AGX_FWD_TRIG_LEVEL, 0), -3);
    CHECK_EQ(agx_fwd_add(&t, 2448, 140, AGX_FWD_TRIG_LEVEL, 0), -3);
    CHECK_EQ(agx_fwd_add(&t, 2451, 140, AGX_FWD_TRIG_LEVEL, 0), -3);
    CHECK_EQ(agx_fwd_add(&t, 2806, 140, AGX_FWD_TRIG_LEVEL, 0), -3);
    CHECK_EQ(agx_fwd_add(&t, 2800, 139, AGX_FWD_TRIG_LEVEL, 0), -3);
#ifdef AGX_GUEST_FW1_IRQ
    CHECK_EQ(agx_fwd_add(&t, 2800, 148, AGX_FWD_TRIG_LEVEL, 0), -3); /* the INTID range ends at 147 with the gfx1-asc rows */
    CHECK_EQ(agx_fwd_add(&t, 2800, 144, AGX_FWD_TRIG_LEVEL, 0), 0);  /* 144 is in range now (the vector is the proven 2800's) */
    t.n = 0;
#else
    CHECK_EQ(agx_fwd_add(&t, 2800, 144, AGX_FWD_TRIG_LEVEL, 0), -3);
    /* the gfx1-asc vectors are refused without AGX_GUEST_FW1_IRQ */
    CHECK_EQ(agx_fwd_add(&t, 2801, 144, AGX_FWD_TRIG_LEVEL, 4), -3);
    CHECK_EQ(agx_fwd_add(&t, 2804, 147, AGX_FWD_TRIG_LEVEL, 7), -3);
#endif
    CHECK_EQ(agx_fwd_add(&t, 2800, 140, 1, 0), -3); /* no EDGE kind */
    CHECK_EQ(agx_fwd_add(&t, 2800, 140, 3, 0), -3);
    CHECK_EQ(agx_fwd_add(&t, 2805, 140, AGX_FWD_TRIG_LEVEL, 0), -3); /* just past the gfx1-asc vectors, never allowed */
    CHECK_EQ(t.n, 0);
    CHECK_EQ(agx_fwd_add(0, 2800, 140, AGX_FWD_TRIG_LEVEL, 0), -3);
}

TEST(full_table_returns_minus_one)
{
    struct agx_fwd_table t;
    agx_fwd_init(&t);
    CHECK_EQ(agx_fwd_default_rows(&t, true), 0);
    CHECK_EQ(t.n, AGX_FWD_ROWS);
    CHECK_EQ(agx_fwd_add(&t, 2800, 140, AGX_FWD_TRIG_LEVEL, 0), -1);
}

TEST(row_450_only_when_asked)
{
    struct agx_fwd_table t;
    agx_fwd_init(&t);
    CHECK_EQ(agx_fwd_default_rows(&t, true), 0);
#ifdef AGX_GUEST_FW1_IRQ
    CHECK_EQ(t.n, 8);
#else
    CHECK_EQ(t.n, 4);
#endif
    const struct agx_fwd_row *r = agx_fwd_by_vector(&t, 450);
    CHECK(r && r->intid == 143 && r->trigger == AGX_FWD_TRIG_LEVEL && r->port == 3);
    struct agx_fwd_table u;
    agx_fwd_init(&u);
    agx_fwd_default_rows(&u, false);
    CHECK(agx_fwd_by_vector(&u, 450) == 0);
    /* the plan refuses a row that is not in the table */
    struct agx_fwd_row foreign = {450, 143, 0, 2, 3, 1};
    struct agx_fwd_step st[2];
    CHECK_EQ(agx_fwd_eoi_plan(&u, &foreign, st), -1);
    CHECK_EQ(agx_fwd_eoi_plan(&u, 0, st), -1);
}

TEST(eoi_plan_refuses_one_past_end_and_interior)
{
    struct agx_fwd_table t;
    agx_fwd_init(&t);
    CHECK_EQ(agx_fwd_default_rows(&t, false), 0);
#ifdef AGX_GUEST_FW1_IRQ
    t.n = 3; /* the three proven rows: this test is about the end of the table */
#endif
    CHECK_EQ(t.n, 3);
    struct agx_fwd_step st[2];
    u32 before = t.latched;
    CHECK_EQ(agx_fwd_eoi_plan(&t, &t.row[t.n], st), -1);
    CHECK_EQ(t.latched, before);
    /* an interior pointer (old range check accepted it) is refused too */
    const struct agx_fwd_row *interior = (const struct agx_fwd_row *)((const u8 *)&t.row[2] + 4);
    CHECK_EQ(agx_fwd_eoi_plan(&t, interior, st), -1);
    CHECK_EQ(t.latched, before);
    CHECK_EQ(agx_fwd_eoi_plan(&t, &t.row[2], st), 1);
    CHECK_EQ(t.latched, before + 1);
}

/* The vGIC wiring lookups: model-vector mapping for hw_mask and the LR EOI decode for the fold. */

TEST(by_model_vector_maps_spi_base_plus_intid_minus_32)
{
    struct agx_fwd_table t;
    agx_fwd_init(&t);
    agx_fwd_default_rows(&t, false);
    CHECK(agx_fwd_by_model_vector(&t, 96, 96 + 140 - 32) == agx_fwd_by_intid(&t, 140));
    CHECK(agx_fwd_by_model_vector(&t, 96, 96 + 142 - 32) == agx_fwd_by_vector(&t, 2465));
    CHECK(agx_fwd_by_model_vector(&t, 96, 96 - 1) == 0);   /* below the base */
#ifdef AGX_GUEST_FW1_IRQ
    CHECK(agx_fwd_by_model_vector(&t, 96, 96 + 147 - 32) == agx_fwd_by_vector(&t, 2804)); /* the gfx1-asc rows */
    CHECK(agx_fwd_by_model_vector(&t, 96, 96 + 144 - 32) == agx_fwd_by_vector(&t, 2801));
    CHECK(agx_fwd_by_model_vector(&t, 96, 96 + 148 - 32) == 0); /* INTID past the AGX range */
#else
    CHECK(agx_fwd_by_model_vector(&t, 96, 96 + 144 - 32) == 0); /* INTID past the AGX range */
#endif
    CHECK(agx_fwd_by_model_vector(&t, 96, 96 + 96 - 32) == 0);  /* a v xHCI INTID is no AGX row */
}

TEST(lr_eoi_decodes_the_guests_eoi_of_a_row)
{
    struct agx_fwd_table t;
    agx_fwd_init(&t);
    agx_fwd_default_rows(&t, false);
    const struct agx_fwd_row *row = 0;
    /* LR: INTID 140, state 0 (inactive): an EOI */
    CHECK(agx_fwd_lr_eoi(&t, 140, false, &row) && row == agx_fwd_by_intid(&t, 140));
    /* a free LR per the ELRSR bit counts as inactive too */
    CHECK(agx_fwd_lr_eoi(&t, 142, true, &row) && row->vector == 2465);
    /* HW LRs, zero LRs and foreign INTIDs are not EOIs */
    CHECK(!agx_fwd_lr_eoi(&t, 140 | USBPT_LR_HW, false, &row));
    CHECK(!agx_fwd_lr_eoi(&t, 0, true, &row));
    CHECK(!agx_fwd_lr_eoi(&t, 96, true, &row)); /* USBPT's v xHCI INTID */
    CHECK(!agx_fwd_lr_eoi(&t, 143, false, &row)); /* 450's INTID: no such row without with_450 */
    /* active (state 1) LRs are not EOIs */
    CHECK(!agx_fwd_lr_eoi(&t, 140 | (1ULL << USBPT_LR_STATE_SHIFT), false, &row));
}

TEST(event_classify_decodes_the_aic_event_word)
{
    struct agx_fwd_table t;
    agx_fwd_init(&t);
    agx_fwd_default_rows(&t, false);
    const struct agx_fwd_row *row = 0;
    u32 ev2800 = (1u << USBPT_EV_TYPE_SHIFT) | 2800; /* die 0, vector 2800 */
    u32 ev2465 = (1u << USBPT_EV_TYPE_SHIFT) | 2465;
    CHECK(agx_fwd_event_classify(&t, ev2800, 3104, &row) == AGX_EV_ROW && row->intid == 140);
    CHECK(agx_fwd_event_classify(&t, ev2465, 3104, &row) == AGX_EV_ROW && row->vector == 2465);
    /* die 1: vector = die * irqs_per_die + low bits; 3104 + 2800 names die-1's 2800 */
    CHECK(agx_fwd_event_classify(&t, (1u << USBPT_EV_TYPE_SHIFT) | (1u << USBPT_EV_DIE_SHIFT) | 2800, 3104, &row) == AGX_EV_FOREIGN);
    /* a USBPT vector and non-HW events are no AGX rows */
    CHECK(agx_fwd_event_classify(&t, (1u << USBPT_EV_TYPE_SHIFT) | 1483, 3104, &row) == AGX_EV_FOREIGN);
    row = 0;
    CHECK(agx_fwd_event_classify(&t, 0, 3104, &row) == AGX_EV_NONE);
    CHECK(agx_fwd_event_classify(&t, 2u << USBPT_EV_TYPE_SHIFT, 3104, &row) == AGX_EV_NONE);
    CHECK(row == 0);
}

#ifdef AGX_GUEST_FW1_IRQ
/* task H gap 4: the gfx1-asc rows, AIC 2801..2804 -> INTIDs 144..147, level, after the three proven rows */
TEST(fw1_rows_are_2801_to_2804_level_after_the_proven_three)
{
    struct agx_fwd_table t;
    agx_fwd_init(&t);
    CHECK_EQ(agx_fwd_default_rows(&t, false), 0);
    CHECK_EQ(t.n, 7);
    /* the order of the first three does not move */
    CHECK(t.row[0].vector == 2800 && t.row[0].intid == 140 && t.row[1].vector == 2463 && t.row[1].intid == 141);
    CHECK(t.row[2].vector == 2465 && t.row[2].intid == 142 && t.row[2].trigger == AGX_FWD_TRIG_LATCH);
    for (u32 i = 0; i < 4; i++) {
        const struct agx_fwd_row *r = agx_fwd_by_vector(&t, 2801 + i);
        CHECK(r && r->intid == 144 + i && r->trigger == AGX_FWD_TRIG_LEVEL && r->port == 4 + i && r->owner == AGX_FWD_OWN_AGX && r->used);
        CHECK(r == &t.row[3 + i]);
        CHECK(agx_fwd_by_intid(&t, 144 + i) == r);
    }
    CHECK(agx_fwd_by_vector(&t, 450) == 0 && agx_fwd_by_intid(&t, 143) == 0);
    /* with 450 the INTID 143 row sits between, still level, and the table is exactly full */
    agx_fwd_init(&t);
    CHECK_EQ(agx_fwd_default_rows(&t, true), 0);
    CHECK_EQ(t.n, AGX_FWD_ROWS);
    CHECK(t.row[3].vector == 450 && t.row[3].intid == 143 && t.row[4].vector == 2801);
    CHECK_EQ(agx_fwd_add(&t, 2800, 140, AGX_FWD_TRIG_LEVEL, 0), -1);
}

TEST(fw1_rows_reject_what_is_not_theirs)
{
    struct agx_fwd_table t;
    agx_fwd_init(&t);
    CHECK_EQ(agx_fwd_add(&t, 2801, 143, AGX_FWD_TRIG_LEVEL, 4), 0);   /* 143 is in the INTID range (450's slot); the vector is allowed */
    t.n = 0;
    CHECK_EQ(agx_fwd_add(&t, 2801, 148, AGX_FWD_TRIG_LEVEL, 4), -3);  /* INTID past 147 */
    CHECK_EQ(agx_fwd_add(&t, 2801, 139, AGX_FWD_TRIG_LEVEL, 4), -3);  /* below 140 */
    CHECK_EQ(agx_fwd_add(&t, 2805, 144, AGX_FWD_TRIG_LEVEL, 4), -3);  /* not a gfx1-asc vector */
    CHECK_EQ(agx_fwd_add(&t, 2800 - 1, 144, AGX_FWD_TRIG_LEVEL, 4), -3); /* 2799: gfx-asc role UNKNOWN, still refused */
    CHECK_EQ(agx_fwd_add(&t, 2802, 144, 1, 4), -3);                   /* no EDGE kind */
    CHECK_EQ(agx_fwd_add(&t, 2802, 144, AGX_FWD_TRIG_LEVEL, 4), 0);
    CHECK_EQ(agx_fwd_add(&t, 2802, 145, AGX_FWD_TRIG_LEVEL, 4), -2);  /* duplicate vector */
    CHECK_EQ(agx_fwd_add(&t, 2803, 144, AGX_FWD_TRIG_LEVEL, 4), -2);  /* duplicate INTID */
}

TEST(fw1_row_takes_a_level_event_and_unmasks_on_eoi)
{
    static struct fake_aic a;
    struct agx_fwd_table t;
    agx_fwd_init(&t);
    agx_fwd_default_rows(&t, false);
    const struct agx_fwd_row *row = 0;
    u32 line = 0;
    u32 ev = (1u << USBPT_EV_TYPE_SHIFT) | 2803;
    CHECK(agx_fwd_event_classify(&t, ev, 3104, &row) == AGX_EV_ROW && row->intid == 146);
    a.level[2803] = 1;
    CHECK(aic_iack(&a, 2803));
    line = row->intid;
    struct agx_fwd_step st[2];
    CHECK_EQ(agx_fwd_eoi_plan(&t, row, st), 2);
    CHECK(st[0].op == AGX_FWD_STEP_LINE0 && st[0].arg == 146 && st[1].op == AGX_FWD_STEP_MASK_CLR && st[1].arg == 2803);
    apply(&a, st, 2, &line);
    CHECK_EQ(line, 0);
    CHECK(aic_iack(&a, 2803)); /* the level is still high: delivered again */
    CHECK_EQ(t.latched, 0);
    /* the guest's software EOI of INTID 146 decodes to the row */
    const struct agx_fwd_row *eoi = 0;
    CHECK(agx_fwd_lr_eoi(&t, 146, false, &eoi) && eoi == row);
    CHECK(!agx_fwd_lr_eoi(&t, 148, false, &eoi));
}
#endif
