/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* AIC-to-vGIC forwarder rows for the Apple GPU (design 8.2, Rulings D-7, D-12). Pure: no MMIO, no globals, no print.
 * Row semantics follow usbpt_irq.h: the AIC IACK read acks the event and automasks the vector; the row's
 * SPI line goes high in the vGIC model; the guest's EOI makes the plan below.
 * INTID map (D-7; vector numbers and ADT indices [PROVEN] from the sgx/gfx-asc ADT `interrupts`, ioreg:12295/12325 via
 * recon-el2-gpu.md:33/42; all T6050 AIC vectors are level-triggered [PROVEN per README:96-97, observation ASCWrap-v6 17]):
 * 140 AIC 2800 (gfx-asc), 141 AIC 2463 (sgx idx 6), 142 AIC 2465 (sgx idx 7, SAPT), 143 reserved for AIC 450. */

#ifndef AGX_IRQFWD_H
#define AGX_IRQFWD_H

#include "types.h"
#include "usbpt_irq.h" /* USBPT_EV_* shifts, USBPT_LR_* ICH_LR_EL2 field pins */
#include "dbg/dbg_config.h" /* AGX_GUEST_FW1_IRQ: defined only via build/dbg_cfg.h (host tests: -DDBG_HOST and -DAGX_GUEST_FW1_IRQ); include this before testing it */

/* per-row diagnostic counters (el2_usbpt.h struct el2_usbpt_stat agx_*, `monitor el2vgic`): only where that struct exists (USBPT=1); the argument is the counter's address */
#ifdef USBPT
#define AGX_STAT(p) ((void)__atomic_fetch_add((p), 1, __ATOMIC_RELAXED))
#else
#define AGX_STAT(p) ((void)0)
#endif

#define AGX_FWD_TRIG_LEVEL 0
#define AGX_FWD_TRIG_LATCH 2 /* SAPT: EOI lowers the line, never MaskClr (no device-side ack, D 25.3 [PROVEN negative]) */
#define AGX_FWD_OWN_AGX 2
/* AGX_GUEST_FW1_IRQ=1 (task H gap 4): four more rows for the gfx1-asc lines AIC 2801..2804 -> INTID 144..147, all LEVEL, port 4..7 (the roles of the
 * four vectors are UNKNOWN, Q-H4: the numbers follow the vector order; the proven driver polls role 1 and connects none of them). With the switch off
 * the table, the allow list and the INTID range are exactly the three rows of D-7 plus the disabled 450 slot. */
#ifdef AGX_GUEST_FW1_IRQ
#define AGX_FWD_ROWS 8u
#define AGX_FWD_FW1_VECTOR_FIRST 2801u
#define AGX_FWD_FW1_INTID_FIRST 144u
#define AGX_FWD_FW1_ROWS 4u
#else
#define AGX_FWD_ROWS 4u
#endif

struct agx_fwd_row {
    u32 vector, intid;
    u8 trigger, owner, port, used;
};

struct agx_fwd_table {
    struct agx_fwd_row row[AGX_FWD_ROWS];
    u32 n;
    u32 latched; /* LATCH rows whose vector stays masked after an EOI */
};

enum { AGX_FWD_STEP_LINE0, AGX_FWD_STEP_MASK_CLR };

struct agx_fwd_step {
    u8 op;
    u32 arg; /* LINE0: INTID, MASK_CLR: AIC vector */
};

/* NONE: not a HW event; FOREIGN: HW vector in no row; ROW: *row is set. Same event word as usbpt_event_classify. */
enum agx_ev { AGX_EV_NONE, AGX_EV_FOREIGN, AGX_EV_ROW };

void agx_fwd_init(struct agx_fwd_table *t);
/* 0 ok; -1 full; -2 duplicate vector or INTID; -3 vector not in {2800, 2463, 2465, 450} (AGX_GUEST_FW1_IRQ: and 2801..2804), INTID outside 140..143 (AGX_GUEST_FW1_IRQ: 140..147), trigger not LEVEL/LATCH, or t NULL */
int agx_fwd_add(struct agx_fwd_table *t, u32 vector, u32 intid, u8 trigger, u8 port);
/* (2800,140,LEVEL,0) (2463,141,LEVEL,1) (2465,142,LATCH,2) [(450,143,LEVEL,3)] [AGX_GUEST_FW1_IRQ: (2801,144,LEVEL,4) (2802,145,LEVEL,5) (2803,146,LEVEL,6) (2804,147,LEVEL,7)]; first agx_fwd_add error is returned */
int agx_fwd_default_rows(struct agx_fwd_table *t, bool with_450);
const struct agx_fwd_row *agx_fwd_by_vector(const struct agx_fwd_table *t, u32 vector);
const struct agx_fwd_row *agx_fwd_by_intid(const struct agx_fwd_table *t, u32 intid);
/* The model's SPI vector is spi_vector_base + intid - 32 (as usbpt_irq_by_model_vector). */
const struct agx_fwd_row *agx_fwd_by_model_vector(const struct agx_fwd_table *t, u32 spi_vector_base, u32 model_vector);
/* The AIC event word decode is usbpt's (USBPT_EV_* shifts): die * irqs_per_die + low bits, HW type only. */
enum agx_ev agx_fwd_event_classify(const struct agx_fwd_table *t, u32 event, u32 irqs_per_die, const struct agx_fwd_row **row);
/* Fills steps[]; returns the step count. LEVEL: LINE0 then MASK_CLR (2). LATCH: LINE0 only (1), t->latched++. -1: row is NULL or not a row of t. */
int agx_fwd_eoi_plan(struct agx_fwd_table *t, const struct agx_fwd_row *row, struct agx_fwd_step steps[2]);
/* True when lr is a software EOI of a row's INTID: not HW, state inactive (a set elrsr_bit counts as inactive), same decode as usbpt_lr_eoi. */
bool agx_fwd_lr_eoi(const struct agx_fwd_table *t, u64 lr, bool elrsr_bit, const struct agx_fwd_row **row);

#endif
