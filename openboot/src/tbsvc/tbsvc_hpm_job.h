/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* tbsvc_hpm_job.h: the HPM mediator's register transfers as a split job. Pure: no hardware, no clock, no wait, no allocation.
 *
 * The mediator (tbcore/hpm_mediator.c) is a straight sequence of register reads and writes. At EL2 nothing may hold a guest vCPU for milliseconds, and
 * one SPMI register transfer takes about a hundred microseconds, so the sequence cannot run inside the guest's hypercall. This module runs it in small
 * visits instead: a visit calls the mediator function (hpm_med_enable / hpm_med_disable / hpm_med_irq) from the top; the bus given to the mediator
 * answers each register transfer that is finished from a record, in order, and starts the first one that is not (the platform's `begin`), then the
 * visit lets the platform do ONE non-blocking action of it (`step`: issue a command, or look once at the reply). A transfer that is not finished makes
 * the mediator return HPM_MED_PENDING at once without a state change (hpm_mediator.h), and the next visit repeats the call. A visit therefore costs a
 * few register accesses; the job's length is the sum of its transfers, spread over the visits (the EL2 tick, tbsvc_hpm_el2_work).
 * One job per port at a time. A visit of a job that is not running does nothing.
 */
#ifndef TBSVC_HPM_JOB_H
#define TBSVC_HPM_JOB_H

#include <stdint.h>
#include "../tbcore/hpm_mediator.h"

#ifdef __cplusplus
extern "C" {
#endif

#define HPMJ_STEPS 12u /* register transfers of one job (the longest, SERVICE, has four) */

/* The platform's register transfer. begin only records the request (no hardware access); step does one non-blocking action of it. */
struct hpmj_xfer {
	void *ctx;
	int (*begin)(void *ctx, unsigned port, int write, uint8_t reg, const uint8_t *buf, unsigned len); /* 0, or a negative code: refused */
	/* 1 = still running (call again), 0 = finished (a read's bytes are in rd[0..len)), negative = failed (the code is kept in the record) */
	int (*step)(void *ctx, unsigned port, uint8_t *rd);
};

struct hpmj_rec {
	uint8_t reg, write, len;
	int rc;
	uint8_t data[16];
};

struct hpmj_port {
	struct hpmj_rec rec[HPMJ_STEPS]; /* the finished transfers of the running job, in order */
	unsigned n;      /* how many */
	unsigned cursor; /* the transfer the current repeat of the mediator call is at */
	int active;      /* a transfer is begun and not finished */
	struct hpmj_rec cur; /* the request of the active transfer (a read's bytes are filled in when it finishes) */
	unsigned visits;
};

struct hpmj {
	struct hpmj_xfer x;
	struct hpm_med_bus bus; /* the mediator's bus: reads and writes answered from the record, or started */
	struct hpmj_port p[2];  /* port 2, port 3 */
};

void hpmj_init(struct hpmj *j, const struct hpmj_xfer *x);
const struct hpm_med_bus *hpmj_bus(struct hpmj *j);
typedef int (*hpmj_fn)(struct hpm_med *m, unsigned port);

/* One visit. Returns HPM_MED_PENDING while the job is not finished, else what `fn` returned (the record is cleared: the next visit starts a new job). */
int hpmj_visit(struct hpmj *j, struct hpm_med *m, unsigned port, hpmj_fn fn);
/* Drop the record and any active transfer of the port (a job that is given up). */
void hpmj_abort(struct hpmj *j, unsigned port);
/* Visits of the running job so far (0 when none) */
unsigned hpmj_visits(const struct hpmj *j, unsigned port);

#ifdef __cplusplus
}
#endif

#endif
