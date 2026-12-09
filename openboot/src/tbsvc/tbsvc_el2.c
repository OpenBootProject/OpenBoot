/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* tbsvc_el2.c: EL2 glue of the TB service (TB_SVC=1 only). The dispatcher and the allow-list are in tbsvc.c / tbsvc_allow.c.
 *
 * No handler is registered yet: every TB call answers TBSVC_E_NOSYS (port 1 and bad ports are refused first), so enabling the
 * switch changes nothing a guest can observe except these answers. When handlers arrive, the one that needs serialisation
 * between vCPUs supplies `plat.lock` (guest vCPUs may HVC concurrently; the counters here are diagnostics and may race
 * harmlessly).
 */
#include "tbsvc_el2.h"
#include "../dbg/dbg_config.h"
#ifdef TB_SVC_PWR
#include "tbsvc_irq_el2.h"
#endif

/* Statically initialised: no run-time init, so two vCPUs racing the first call cannot half-initialise it. */
static struct tbsvc g_svc = {.tabs = &tbsvc_tabs_default};

struct tbsvc *tbsvc_el2_instance(void)
{
	return &g_svc;
}

void tbsvc_el2_hvc(uint64_t *x)
{
	uint64_t a[4] = {x[1], x[2], x[3], x[4]};
	uint64_t r[4];

	tbsvc_dispatch(&g_svc, x[0], a, r);
	x[0] = r[0];
	x[1] = r[1];
	x[2] = r[2];
	x[3] = r[3];
}
