// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* usbpt_irq.c: the forwarder table, AIC event decode, EOI order and the LR EOI test. */
#include "dbg_test.h"
#include "usbpt_irq.h"
#include <string.h>

static struct usbpt_irq_table t;
static const struct usbpt_irq_row *r;

TEST(irq_add_rules)
{
    usbpt_irq_init(&t);
    CHECK(usbpt_irq_add(&t, 0x5cb, 101, USBPT_TRIG_LEVEL, USBPT_OWN_XHCI, 1) == 0);
    CHECK(usbpt_irq_add(&t, 0x5cb, 102, 0, 1, 2) == -2);
    CHECK(usbpt_irq_add(&t, 0x5d0, 101, 0, 1, 2) == -2);
    CHECK(usbpt_irq_add(&t, 0x5d0, 31, 0, 1, 2) == -3);
    CHECK(usbpt_irq_add(&t, 0x5d0, 1020, 0, 1, 2) == -3);
    CHECK(usbpt_irq_add(&t, 0x5d0, 102, 2, 1, 2) == -3);
    for (u32 i = 1; i < USBPT_ROWS; i++)
        CHECK(usbpt_irq_add(&t, 0x600 + i, 110 + i, 0, 1, i) == 0);
    CHECK(usbpt_irq_add(&t, 0x700, 200, 0, 1, 0) == -1);
}

TEST(irq_vec_roundtrip)
{
    usbpt_irq_init(&t);
    usbpt_irq_add(&t, 0x5cb, 101, USBPT_TRIG_LEVEL, USBPT_OWN_XHCI, 1);
    r = usbpt_irq_by_model_vector(&t, 0x200, 0x200 + (101 - 32));
    CHECK(r && r->vector == 0x5cb);
    CHECK(!usbpt_irq_by_model_vector(&t, 0x200, 0x1ff));
    CHECK(!usbpt_irq_by_model_vector(&t, 0x200, 0));
}

TEST(irq_event_decode)
{
    usbpt_irq_init(&t);
    usbpt_irq_add(&t, 0x5cb, 101, USBPT_TRIG_LEVEL, USBPT_OWN_XHCI, 1);
    usbpt_irq_add(&t, 0x1010, 102, USBPT_TRIG_LEVEL, USBPT_OWN_XHCI, 2);
    CHECK(usbpt_event_classify(&t, (1u << 16) | 0x5cb, 0x1000, &r) == USBPT_EV_ROW && r->intid == 101);
    CHECK(usbpt_event_classify(&t, (1u << 24) | (1u << 16) | 0x10, 0x1000, &r) == USBPT_EV_ROW && r->intid == 102);
}

TEST(irq_event_foreign)
{
    usbpt_irq_init(&t);
    usbpt_irq_add(&t, 0x5cb, 101, USBPT_TRIG_LEVEL, USBPT_OWN_XHCI, 1);
    CHECK(usbpt_event_classify(&t, (1u << 16) | 0x5cc, 0x1000, &r) == USBPT_EV_FOREIGN);
    CHECK(usbpt_event_classify(&t, (4u << 16) | 0x5cb, 0x1000, &r) == USBPT_EV_NONE);
    CHECK(usbpt_event_classify(&t, 0, 0x1000, &r) == USBPT_EV_NONE);
}

TEST(irq_take_actions)
{
    usbpt_irq_init(&t);
    usbpt_irq_add(&t, 0x5cb, 101, USBPT_TRIG_LEVEL, USBPT_OWN_XHCI, 1);
    CHECK(t.automask == 1); /* measured at Gate P1 run 3 (UP3): the IACK read masks the vector, the default */
    CHECK(usbpt_take_actions(&t, &t.row[0]) == USBPT_ACT_RAISE);
    t.automask = 0;
    CHECK(usbpt_take_actions(&t, &t.row[0]) == (USBPT_ACT_RAISE | USBPT_ACT_MASK_SET));
}

TEST(irq_eoi_order)
{
    struct usbpt_step s[2];
    struct usbpt_irq_row level = {0x5cb, 101, USBPT_TRIG_LEVEL, USBPT_OWN_XHCI, 1, 1};
    struct usbpt_irq_row edge = {0x5cc, 102, USBPT_TRIG_EDGE, USBPT_OWN_XHCI, 2, 1};
    CHECK(usbpt_eoi_plan(&level, s) == 2);
    CHECK(s[0].op == USBPT_STEP_LINE0 && s[0].arg == 101 && s[1].op == USBPT_STEP_MASK_CLR && s[1].arg == 0x5cb);
    CHECK(usbpt_eoi_plan(&edge, s) == 1 && s[0].op == USBPT_STEP_MASK_CLR && s[0].arg == 0x5cc);
}

TEST(irq_lr_eoi)
{
    usbpt_irq_init(&t);
    usbpt_irq_add(&t, 0x5cb, 101, USBPT_TRIG_LEVEL, USBPT_OWN_XHCI, 1);
    u64 base = (1ULL << 60) | (1ULL << 41) | (0x80ULL << 48) | 101;
    CHECK(usbpt_lr_eoi(&t, base, false, &r) && r->intid == 101);
    CHECK(!usbpt_lr_eoi(&t, base | (1ULL << 62), false, &r));
    CHECK(usbpt_lr_eoi(&t, base | (1ULL << 62), true, &r));
    CHECK(!usbpt_lr_eoi(&t, base | (2ULL << 62), false, &r));
    CHECK(!usbpt_lr_eoi(&t, base | USBPT_LR_HW, false, &r));
    CHECK(!usbpt_lr_eoi(&t, (base & ~0xffffffffULL) | 150, false, &r));
    CHECK(!usbpt_lr_eoi(&t, 0, false, &r));
}

/* A fake AIC (one hardware vector: a device level and a mask bit, the IACK read masks it when automask is on) and a fake vGIC line, driven by
 * the same calls the EL2 forwarder makes: the event take (exc_irq / el2_guest_irq) and the EOI after the guest's EOI (usbpt_fold_eoi). */
struct fake {
    bool dev;    /* the device's level, as the xHCI IMAN.IP & USBSTS.EINT keeps it */
    bool masked; /* the AIC mask bit of the vector */
    bool line;   /* the vGIC SPI line (the model's level) */
    bool hw_automask;
    int raised, eois;
    char trace[16];
    int nt;
};
static struct fake f;

static u32 fake_iack(u32 vector, u32 per_die)
{
    if (!f.dev || f.masked)
        return 0;
    if (f.hw_automask)
        f.masked = true;
    return (USBPT_EV_TYPE_HW << USBPT_EV_TYPE_SHIFT) | ((vector / per_die) << USBPT_EV_DIE_SHIFT) | (vector % per_die);
}

/* the forward path: IACK, classify, raise (and MaskSet when the AIC does not mask by itself); returns true when a row took it */
static bool fake_take(const struct usbpt_irq_table *tb, u32 vector)
{
    const struct usbpt_irq_row *row;
    u32 ev = fake_iack(vector, 0x1000);
    if (usbpt_event_classify(tb, ev, 0x1000, &row) != USBPT_EV_ROW)
        return false;
    u32 a = usbpt_take_actions(tb, row);
    if (a & USBPT_ACT_RAISE) {
        f.line = true;
        f.raised++;
    }
    if (a & USBPT_ACT_MASK_SET)
        f.masked = true;
    return true;
}

/* the guest's EOI seen at the exit: the plan, step by step */
static void fake_eoi(const struct usbpt_irq_row *row)
{
    struct usbpt_step st[2];
    int n = usbpt_eoi_plan(row, st);
    for (int i = 0; i < n; i++) {
        if (st[i].op == USBPT_STEP_LINE0) {
            f.line = false;
            f.trace[f.nt++] = 'L';
        } else {
            f.masked = false;
            f.trace[f.nt++] = 'U';
        }
    }
    f.eois++;
}

static void fake_reset(bool automask)
{
    memset(&f, 0, sizeof f);
    f.hw_automask = automask;
    usbpt_irq_init(&t);
    t.automask = automask;
    usbpt_irq_add(&t, 0x5cb, 101, USBPT_TRIG_LEVEL, USBPT_OWN_XHCI, 1);
}

TEST(irq_default_automask)
{
    usbpt_irq_init(&t);
    CHECK(t.automask == 1);
}

TEST(irq_fwd_masks_until_eoi)
{
    /* device level rises: the IACK read masks the vector, one event raises the line, no second event while it is masked */
    fake_reset(true);
    f.dev = true;
    CHECK(fake_take(&t, 0x5cb) && f.line && f.masked && f.raised == 1);
    CHECK(!fake_take(&t, 0x5cb) && f.raised == 1); /* masked: no storm while the guest runs its ISR */
    /* the guest clears the device level, then EOIs: line low first, unmask second, nothing more arrives */
    f.dev = false;
    fake_eoi(&t.row[0]);
    CHECK(!f.line && !f.masked && f.eois == 1 && memcmp(f.trace, "LU", 2) == 0);
    CHECK(!fake_take(&t, 0x5cb) && !f.line && f.raised == 1);
}

TEST(irq_fwd_level_still_asserted_reinjects)
{
    /* the guest EOIs while the device level is still high: the unmask makes the AIC deliver again, the line rises again, nothing is lost */
    fake_reset(true);
    f.dev = true;
    CHECK(fake_take(&t, 0x5cb) && f.raised == 1);
    fake_eoi(&t.row[0]);
    CHECK(!f.line && !f.masked); /* between the unmask and the next take */
    CHECK(fake_take(&t, 0x5cb) && f.line && f.masked && f.raised == 2);
    f.dev = false;
    fake_eoi(&t.row[0]);
    CHECK(!f.line && !f.masked && !fake_take(&t, 0x5cb) && f.raised == 2);
}

TEST(irq_fwd_no_automask_masks_itself)
{
    /* an AIC that does not mask on the IACK read: the MaskSet action keeps the same order, mask until the EOI */
    fake_reset(false);
    f.dev = true;
    CHECK(fake_take(&t, 0x5cb) && f.line && f.masked);
    CHECK(!fake_take(&t, 0x5cb) && f.raised == 1);
    fake_eoi(&t.row[0]);
    CHECK(fake_take(&t, 0x5cb) && f.raised == 2);
}

TEST(irq_fwd_foreign_never_raised)
{
    /* an event of a vector in no row is not raised and not masked by the forwarder's own steps (the IACK read's automask is the AIC's) */
    fake_reset(true);
    f.dev = true;
    CHECK(!fake_take(&t, 0x5cc) && !f.line && f.raised == 0);
}

TEST(irq_aic_config_enable_word)
{
    u32 out = 0;
    /* iBoot leaves CONFIG.ENABLE (bit 0) clear: the word read is 0xe4000000 on the M5; set bit 0 and touch nothing else */
    CHECK(usbpt_aic_enable_word(0xe4000000u, &out) && out == 0xe4000001u);
    CHECK(usbpt_aic_enable_word(0, &out) && out == 1);
    out = 0x1234;
    CHECK(!usbpt_aic_enable_word(0xe4000001u, &out) && out == 0x1234); /* already set: no write, out untouched */
    CHECK(USBPT_AIC_CONFIG_OFF == 0x14 && USBPT_AIC_CONFIG_ENABLE == 1);
}
