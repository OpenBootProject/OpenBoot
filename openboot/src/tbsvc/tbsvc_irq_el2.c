/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* tbsvc_irq_el2.c: see tbsvc_irq_el2.h (TB_SVC_PWR=1 only). Only init prints. The AIC writes here are MaskSet / MaskClr of a TB row's own vector
 * (the plan's acio / acio-cpu / dart-acio lines of ports 2 and 3, never port 1's: the plan refuses them); no device register is touched. */
#include <string.h>
#include "../dbg/dbg_config.h" /* OB_DCPX (tbirq_dp_policy) comes from build/dbg_cfg.h: include before tbsvc_irq.h */
#include "tbsvc_irq_el2.h"
#include "../adt.h"
#include "../aic.h"
#include "../edk2_handoff.h"
#include "../el2_usbpt.h"
#include "../el2_vgic.h"
#include "../utils.h"

static struct tbirq_plan g_plan;
static struct tbsvc_irq_stats g_st;
static int g_ready;
static struct tbirq_rate g_rate[TBIRQ_MAX_ROWS]; /* the storm window of each row (one take of a level row at a time: it stays masked until the EOI) */
static uint64_t g_win;                            /* TBSVC_IRQ_STORM_WIN_US in CNTPCT ticks */

static int adt_irqs(void *ctx, const char *path, uint32_t *out, unsigned max)
{
	int node = adt_path_offset(adt, path);
	const u8 *p;
	u32 len = 0;
	unsigned n, i;

	(void)ctx;
	if (node < 0 || !(p = adt_getprop(adt, node, "interrupts", &len)) || len % 4)
		return -1;
	n = len / 4;
	for (i = 0; i < n && i < max; i++)
		out[i] = p[4 * i] | (p[4 * i + 1] << 8) | (p[4 * i + 2] << 16) | ((u32)p[4 * i + 3] << 24);
	return (int)n;
}

static int row_of(uint32_t intid)
{
	unsigned port = tbirq_port_of_intid(intid), idx;

	if (port < 2 || !__atomic_load_n(&g_ready, __ATOMIC_ACQUIRE))
		return -1;
	idx = intid - g_plan.p[port - 1].intid_base;
	if (!(g_plan.p[port - 1].flags & TBIRQ_F_NHI_FWD) || idx >= TBIRQ_NFWD)
		return -1;
	/* rows are in plan order: port 2's 30 first when it forwards */
	if (port == 3 && (g_plan.p[1].flags & TBIRQ_F_NHI_FWD))
		idx += TBIRQ_NFWD;
	return idx < g_plan.nrows && g_plan.row[idx].intid == intid ? (int)idx : -1;
}

void tbsvc_irq_el2_init(const void *handoff)
{
	struct tbirq_port_in in[TBIRQ_NPORTS];
	OPENBOOT_TB_EXTENSION mine;
	const OPENBOOT_TB_EXTENSION *rec = edk2_handoff_tb(handoff);
	unsigned i;

	memset(&g_st, 0, sizeof g_st);
	memset(g_rate, 0, sizeof g_rate);
	g_win = mrs(CNTFRQ_EL0) / 1000000u * TBSVC_IRQ_STORM_WIN_US;
	tbirq_fill(in, adt_irqs, NULL);
	tbirq_dp_policy(in);
	tbirq_plan_build(in, &g_plan);
	edk2_handoff_tb_fill(&g_plan, &mine);
	if (!rec) {
		g_st.refused = 1;
		printf("tbsvc: irq no type-23 record in the handoff: no TB row (obtb polls)\n");
		return;
	}
	if (memcmp(rec, &mine, sizeof mine)) {
		g_st.refused = 2;
		printf("tbsvc: irq the type-23 record differs from the plan built now: no TB row (obtb polls)\n");
		return;
	}
	for (i = 0; i < g_plan.nrows; i++) {
		const struct tbirq_row *r = &g_plan.row[i];

		if (el2_usbpt_add_level_row(r->vector, r->intid, USBPT_OWN_TB)) {
			g_st.refused = 3;
			printf("tbsvc: irq row %u (aic %u -> intid %u) not added (table full or taken): %u rows stay, all masked\n", i, r->vector, r->intid, i);
			break;
		}
		g_st.row[i].vector = r->vector;
		g_st.row[i].intid = r->intid;
		g_st.nrows = i + 1;
	}
	for (i = 1; i <= TBIRQ_NPORTS; i++) {
		const struct tbirq_port_out *o = &g_plan.p[i - 1];

		g_st.base[i] = o->intid_base;
		g_st.hpm_intid[i] = (o->flags & TBIRQ_F_HPM_EV) ? o->hpm_intid : 0;
		g_st.flags[i] = o->flags;
		g_st.dp_intid[i] = (o->flags & TBIRQ_F_DP_EV) ? o->dp_intid : 0;
		printf("tbsvc: irq port%u flags 0x%x%s base %u hpm %u dp %u refused %u\n", i, o->flags, i == 1 ? " (debug link: never forwarded)" : "", o->intid_base,
		       g_st.hpm_intid[i], g_st.dp_intid[i], o->refused);
	}
	g_st.ok = !g_st.refused;
	printf("tbsvc: irq %u rows added (usbpt table %u/%u), all masked until the guest enables them and the port's ACIO is on\n", g_st.nrows,
	       el2_usbpt_tbl.n, USBPT_ROWS);
	__atomic_store_n(&g_ready, 1, __ATOMIC_RELEASE);
}

uint32_t tbsvc_irq_el2_hpm_intid(unsigned port)
{
	return port >= 2 && port <= TBIRQ_NPORTS ? g_st.hpm_intid[port] : 0;
}

/* Rows of `port` that exist (added). */
static void port_rows(unsigned port, unsigned *first, unsigned *end)
{
	unsigned i;

	*first = *end = 0;
	for (i = 0; i < g_st.nrows; i++)
		if (g_plan.row[i].port == port) {
			if (*end == 0)
				*first = i;
			*end = i + 1;
		}
}

/* ACIO on: the rows the guest wants come unmasked (their level, if any, is delivered as usual). ACIO off: the flag drops first, then every row is
 * masked; an unmask racing on another vCPU re-checks the flag after its MaskClr (tbsvc_irq_el2_may_unmask's caller pattern in el2_vgic.c) and
 * masks again, so no row stays unmasked with the domain off. Runs inside TB_PWR (no lock, no wait, no print: check_mtp_quiet's rule for that
 * hypercall), so a line already high stays high until the guest's EOI lowers it (the fold's LINE0 step; the MaskClr after it is refused here);
 * obtb stops its ISR from reading the NHI before it asks for ACIO off (D0ExitPreInterruptsDisabled). */
/* the row's storm flag goes and its window restarts (counted when a flag was set) */
static void storm_clear(unsigned r)
{
	if (__atomic_exchange_n(&g_st.row[r].stormed, 0, __ATOMIC_ACQ_REL))
		__atomic_fetch_add(&g_st.storm_clears, 1, __ATOMIC_RELAXED);
	tbirq_rate_reset(&g_rate[r]);
}

void tbsvc_irq_el2_gate(unsigned port, int on)
{
	unsigned i, first, end;

	if (port < 2 || port > TBIRQ_NPORTS || !__atomic_load_n(&g_ready, __ATOMIC_ACQUIRE))
		return;
	port_rows(port, &first, &end);
	if (on) {
		if (__atomic_exchange_n(&g_st.live[port], 1, __ATOMIC_ACQ_REL))
			return;
		__atomic_fetch_add(&g_st.gate_on, 1, __ATOMIC_RELAXED);
		for (i = first; i < end; i++) {
			storm_clear(i); /* a new power-on of the domain: the storm flag of the last one does not carry over */
			if (__atomic_load_n(&g_st.row[i].want, __ATOMIC_ACQUIRE))
				aic_unmask_irq(g_st.row[i].vector);
		}
		return;
	}
	if (!__atomic_exchange_n(&g_st.live[port], 0, __ATOMIC_ACQ_REL))
		return;
	__atomic_fetch_add(&g_st.gate_off, 1, __ATOMIC_RELAXED);
	for (i = first; i < end; i++)
		aic_mask_irq(g_st.row[i].vector);
}

void tbsvc_irq_el2_park(void)
{
	unsigned p, i, first, end;

	for (p = 2; p <= TBIRQ_NPORTS; p++) {
		tbsvc_irq_el2_gate(p, 0);
		port_rows(p, &first, &end);
		for (i = first; i < end; i++)
			el2_vgic_spi_line_now(g_st.row[i].intid, false); /* the guest is gone: no line stays high (the vGIC lock: park only) */
		if (g_st.dp_intid[p]) /* W2b: the DP event line is a virtual line outside the rows (block + 40), raised by el2_guest.c */
			el2_vgic_spi_line_now(g_st.dp_intid[p], false);
	}
}

void tbsvc_irq_el2_want(uint32_t intid, int enable)
{
	int r = row_of(intid);

	if (r < 0)
		return;
	if (__atomic_exchange_n(&g_st.row[r].want, (uint8_t)!!enable, __ATOMIC_ACQ_REL) == 0 && enable)
		storm_clear((unsigned)r); /* the guest enables the SPI again (interrupt connect after a disconnect): its storm flag goes */
}

int tbsvc_irq_el2_may_unmask(uint32_t intid)
{
	int r = row_of(intid);

	if (r < 0)
		return 0;
	if (__atomic_load_n(&g_st.row[r].stormed, __ATOMIC_ACQUIRE) || !__atomic_load_n(&g_st.live[g_plan.row[r].port], __ATOMIC_ACQUIRE)) {
		__atomic_fetch_add(&g_st.refused_unmask, 1, __ATOMIC_RELAXED);
		return 0;
	}
	return 1;
}

void tbsvc_irq_el2_note(uint32_t intid)
{
	int r = row_of(intid);

	if (r < 0)
		return;
	__atomic_fetch_add(&g_st.row[r].ev, 1, __ATOMIC_RELAXED);
	if (tbirq_rate_note(&g_rate[r], mrs(CNTPCT_EL0), g_win, TBSVC_IRQ_STORM) && !__atomic_exchange_n(&g_st.row[r].stormed, 1, __ATOMIC_ACQ_REL))
		__atomic_fetch_add(&g_st.storms, 1, __ATOMIC_RELAXED); /* stays masked: the take leaves it masked, may_unmask refuses */
}

uint32_t tbsvc_irq_el2_dp_intid(unsigned port)
{
	return port >= 2 && port <= TBIRQ_NPORTS ? g_st.dp_intid[port] : 0;
}

void tbsvc_irq_el2_stats(struct tbsvc_irq_stats *out)
{
	memcpy(out, &g_st, sizeof *out);
}
