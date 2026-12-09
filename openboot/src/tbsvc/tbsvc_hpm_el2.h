/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* tbsvc_hpm_el2.h: pre-launch snapshot of the HPM data-status word, the live HPM event path and the registration of TB_HPM_GET / TB_HPM_ACK
 * (TB_SVC_PWR=1). See tbsvc_hpm_el2.c. */
#ifndef TBSVC_HPM_EL2_H
#define TBSVC_HPM_EL2_H
#include <stdbool.h>
#include "tbsvc_hpm.h"

struct tbsvc_hpm_live_stats {
	uint32_t irq;        /* controller events with our status bit (the HPM INTID went high) */
	uint32_t spurious;   /* controller events without it */
	uint32_t late;       /* events while not enabled (the line stays masked) */
	uint32_t svc, queued, lower, busy, bus_err, refused;
	uint32_t foreign_bank, foreign_word; /* the last ENABLE refusal: bank + 1 and its enable word */
	uint32_t st_before, st_after;        /* the controller status word around the last SERVICE ack */
	uint32_t sp_trips;                   /* spurious windows past SPURIOUS_MAX (the line left masked, the guest asked) */
	uint32_t ns_max[3];                  /* the longest ENABLE / DISABLE / SERVICE call, ns (bus-lock wait included) */
	uint32_t err, err_polls, err_us, err_n; /* the last failing SPMI step: reg | phase << 8 | code << 16 | last select byte << 24 (reg 0xff = the job's own bound); polls, us it took; count */
	uint32_t job_ns_max[3];              /* the longest ENABLE / DISABLE / SERVICE job from START to done, ns (the tick waits included) */
	uint32_t wakes, reselects;           /* SPMI WAKEUPs sent after an unacknowledged first command; selects asked again after a wrong echo */
	uint32_t visits, work_ns_max;        /* tick visits that ran SPMI work (all ports), the longest, ns */
};

/* after tbsvc_irq_el2_init (it takes the HPM INTIDs from the plan) */
void tbsvc_hpm_el2_init(void);
/* the guest is gone: DISABLE of every enabled port (prints) */
void tbsvc_hpm_el2_park(void);
/* el2_usbpt_irq_take: true when `ev` is the SPMI controller line of an HPM path (taken; quiet) */
bool tbsvc_hpm_irq_event(uint32_t ev);
/* the per-bus try-lock of nub-spmi-a<bus> (0 = a0, the bus of hpm0 and hpm1) for every post-launch SPMI user */
int tbsvc_hpm_el2_bus_trylock(unsigned bus);
void tbsvc_hpm_el2_bus_unlock(unsigned bus);
/* el2_work_tick (every vCPU's tick, TB_SVC_PWR images): one visit of the running HPM jobs; never waits, never prints */
void tbsvc_hpm_el2_work(void);
/* `tbsvc irq` */
void tbsvc_hpm_el2_stats(unsigned port, struct tbsvc_hpm_live_stats *out, uint32_t *enabled, uint32_t *intid, uint32_t *aic_line);
#endif
