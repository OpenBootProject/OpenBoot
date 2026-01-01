/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* INPUT_SVC=tick: the EL2 side of the tick-hosted input service (input_svc_tick.c is the pure part). */

#ifndef EL2_INPUT_SVC_H
#define EL2_INPUT_SVC_H

#include "types.h"

struct input_status;

/* Main core, before the jump, once the driver is quiet (input_handover): from now on el2_input_svc_tick may run. */
void el2_input_svc_start(struct input_status *s);

/* Any vCPU, first thing in its tick. Does nothing before el2_input_svc_start. A gate, a trylock and a bounded run (see input_svc_tick.h);
 * prints nothing, waits for nothing, allocates nothing. */
void el2_input_svc_tick(void);

/* The obhid claim hypercall's wait in a tick image (el2_obhid.c claim_wait, claim_req already raised): input_svc_claim_inline on this file's try-lock.
 * Returns 0 (taken) or OBHID_CLAIM_BUSY. Before el2_input_svc_start nothing runs and the state is not SERVICED, so the claim never gets here. */
s64 el2_input_svc_claim(struct input_status *s, u64 bound_ticks);

/* The input status page the tick service serves, NULL before el2_input_svc_start (the tick status line reads the claim and the trackpad firmware from it). */
struct input_status *el2_input_svc_status(void);

#endif
