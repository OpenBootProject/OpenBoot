/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* AIC-to-vGIC forwarder table: a row is (AIC vector, INTID, trigger, owner tag, port). Pure: no MMIO, no globals, no print.
 * The table is the caller's; EL2 holds it for the guest's life and it reads and writes no USB register.
 * INTID map: 96 virtual xHCI, 97 vANS, 98 the native ANS node (el2_ans_native.h), 99 free, 149 SMC telemetry changes (smc_telem.h), 100 + port passed xHCI; 110 + port PD is reserved; the Thunderbolt lines
 * are blocks of 64 from 512 (tbsvc/tbsvc_irq.h: 576.. port 2, 640.. port 3). */

#ifndef USBPT_IRQ_H
#define USBPT_IRQ_H

#include "dbg/dbg_config.h"
#include "types.h"

#define USBPT_INTID_XHCI(port) (100u + (port))
#ifdef TB_SVC_PWR
/* the Thunderbolt rows (tbsvc/tbsvc_irq_el2.c: 30 per port, ports 2 and 3) beside the USB / ANS ones; other images keep 8 */
#define USBPT_ROWS 72u
#else
#define USBPT_ROWS 8u
#endif
#define USBPT_INTID_MIN 32u
#define USBPT_INTID_MAX 1019u

#define USBPT_TRIG_LEVEL 0
#define USBPT_TRIG_EDGE 1
#define USBPT_OWN_XHCI 1
#define USBPT_OWN_ANS 2    /* the native ANS completion line */
#define USBPT_OWN_TB 3     /* a Thunderbolt acio / acio-cpu / dart-acio line (TB_SVC_PWR, tbsvc/tbsvc_irq_el2.c) */
#define USBPT_PORT_OTHER 7 /* the port number of a row that is no USB port: only a counter index */

/* AIC event word, as aic_regs.h */
#define USBPT_EV_DIE_SHIFT 24
#define USBPT_EV_TYPE_SHIFT 16
#define USBPT_EV_TYPE_HW 1u

/* ICH_LR_EL2 fields, pinned to arm_cpu_regs.h by el2_vgic.c */
#define USBPT_LR_STATE_SHIFT 62
#define USBPT_LR_HW (1ULL << 61)

/* The level-triggered forward sequence of a row (xHCI interrupter 0 is AIC vector 1483 on drd2, level; measured at Gate P1 run 3):
 *   1. the AIC asserts the event while the device level is high and the vector is unmasked; EL2 reads the IACK/event register: that read acks the
 *      event AND masks the vector (automask = 1), so the same level cannot re-deliver while the guest services it;
 *   2. usbpt_event_classify finds the row; usbpt_take_actions says RAISE: the row's SPI line goes high in the vGIC model (el2_vgic_spi_line_now),
 *      plus an explicit MaskSet only when automask is 0;
 *   3. the guest takes the interrupt, clears the device level (IMAN.IP / USBSTS.EINT) and EOIs/deactivates the virtual interrupt: the LR comes back
 *      inactive (the LR carries the EOI bit, so the exit follows promptly) and usbpt_lr_eoi names the row (el2_vgic.c usbpt_fold_eoi);
 *   4. usbpt_eoi_plan: LINE0 first (the model's line goes low), MASK_CLR second (the vector is unmasked). The owner of a vector EOIs with MaskClr
 *      after the device level is dealt with; nothing else unmasks it but the guest's own SPI enable write.
 *   5. a level still asserted at step 4 (the guest EOI'd before clearing the device) makes the AIC deliver again as soon as the vector is unmasked:
 *      back to step 1, the line rises again, the interrupt is not lost. Line 0 before the unmask is what makes this safe: an unmask first could
 *      leave a re-fire taken between the two steps with its line cleared afterwards, masked for ever.
 * An edge row has no line to lower: its plan is MASK_CLR alone. Tested on the host against a fake AIC in tests/dbg_host/test_usbpt_irq.c. */
/* AIC global CONFIG (irq-apple-aic.c AIC2_CONFIG, shared by AIC v2 and v3): iBoot leaves ENABLE (bit 0) clear on the M5 (0xe4000000 read at Gate P1
 * run 2) and nothing is delivered until EL2 sets it; Linux sets it at probe. The one AIC write of the forwarder besides MaskSet/MaskClr. */
#define USBPT_AIC_CONFIG_OFF 0x14u
#define USBPT_AIC_CONFIG_ENABLE 1u

#define USBPT_ACT_RAISE 1u
#define USBPT_ACT_MASK_SET 2u

struct usbpt_irq_row {
    u32 vector, intid;
    u8 trigger, owner, port, used;
};

struct usbpt_irq_table {
    struct usbpt_irq_row row[USBPT_ROWS];
    u32 n;
    u8 automask; /* the AIC masks a delivered vector itself: 1 by default (measured, UP3), 0 adds an explicit MaskSet */
};

enum usbpt_ev { USBPT_EV_NONE, USBPT_EV_FOREIGN, USBPT_EV_ROW };

enum { USBPT_STEP_LINE0, USBPT_STEP_MASK_CLR };

struct usbpt_step {
    u8 op;
    u32 arg; /* LINE0: INTID, MASK_CLR: AIC vector */
};

/* True and *out = cfg | ENABLE when ENABLE is clear (a write is needed); false, *out untouched, when it is already set. Only bit 0 changes. */
bool usbpt_aic_enable_word(u32 cfg, u32 *out);
void usbpt_irq_init(struct usbpt_irq_table *t);
/* 0, -1 table full, -2 duplicate vector or INTID, -3 INTID out of range or trigger > 1 */
int usbpt_irq_add(struct usbpt_irq_table *t, u32 vector, u32 intid, u8 trigger, u8 owner, u8 port);
const struct usbpt_irq_row *usbpt_irq_by_vector(const struct usbpt_irq_table *t, u32 vector);
const struct usbpt_irq_row *usbpt_irq_by_intid(const struct usbpt_irq_table *t, u32 intid);
/* The model's SPI vector is spi_vector_base + intid - 32. */
const struct usbpt_irq_row *usbpt_irq_by_model_vector(const struct usbpt_irq_table *t, u32 spi_vector_base, u32 model_vector);
/* NONE: not a HW event (the old path owns it); FOREIGN: HW vector in no row; ROW: *row is set. */
enum usbpt_ev usbpt_event_classify(const struct usbpt_irq_table *t, u32 event, u32 irqs_per_die, const struct usbpt_irq_row **row);
u32 usbpt_take_actions(const struct usbpt_irq_table *t, const struct usbpt_irq_row *row);
/* Fills steps (at most 2), returns the count; the line goes low before the vector is unmasked. */
int usbpt_eoi_plan(const struct usbpt_irq_row *row, struct usbpt_step steps[2]);
/* True when lr is a software EOI of a row's INTID: not HW, state inactive (a set elrsr_bit counts as inactive). */
bool usbpt_lr_eoi(const struct usbpt_irq_table *t, u64 lr, bool elrsr_bit, const struct usbpt_irq_row **row);

#endif
