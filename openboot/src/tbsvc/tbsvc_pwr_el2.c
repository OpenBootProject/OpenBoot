/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* tbsvc_pwr_el2.c: EL2 glue of TB_PWR (TB_SVC_PWR=1 only): the per-port tables from the ADT and the PMGR records, the raw register
 * access, CNTPCT, the leaf lock, the handler registration, the park hook and the snapshot for the monitor.
 *
 * Runtime path (the guest's HVC on its own vCPU): tbsvc_dispatch -> tbsvc_pwr_handler (tbsvc_pwr.c) -> the callbacks below. They
 * are leaves: one MMIO access, a counter read, or one atomic. Nothing on that path prints, waits, allocates or takes an el2_vm lock
 * (tests/dbg_host/check_mtp_quiet.sh walks it). Only init (pre-launch) and park (guest gone) print.
 * Writes, all volatile (a reboot cures them): PS words of the port's ACIO closure (never a was-on word, never port 1's), the CIO
 * reconfig register (one edge per domain cycle) and the port's LSTX pin word. Nothing persistent.
 */
#include <string.h>
#include "../dbg/dbg_config.h"
#include "tbsvc_pwr_el2.h"
#include "tbsvc_el2.h"
#include "tbsvc_rc_el2.h"
#include "tbsvc_irq_el2.h"
#include "tbsvc_hpm_el2.h"
#ifdef OB_DCPX
#include "../dcpx/dcpx_el2.h"
#endif
#if defined(OB_DCPX)
#include "tbsvc_dpclk_el2.h"
#endif
#include "../adt.h"
#include "../pmgr.h"
#include "../utils.h"

#define RECONFIG_REG 0x280620060ULL /* the CIO reconfig register (tb_pmgr_ps.h, tbmon_w.c): port 2 write 0x4, busy 0x8 */
#define PARK_WAIT_US 50000u         /* per port, guest gone */

static struct tbsvc_pwr g_pw;
static struct tbp_port g_tab[2];
static uint32_t g_lock; /* 0 free, 1 held: a trylock, never spun on */
static struct tbsvc_pwr_hw g_hw;
static int g_ready;

static uint32_t pw_rd(void *ctx, uint64_t pa)
{
	(void)ctx;
	return read32(pa);
}

static void pw_wr(void *ctx, uint64_t pa, uint32_t v)
{
	(void)ctx;
	write32(pa, v);
}

static uint64_t pw_now(void *ctx)
{
	(void)ctx;
	return mrs(CNTPCT_EL0);
}

/* worst-case access cost for the call deadline (tbsvc_pwr.h TBPWR_ACCESS_*): the PMGR block at 0x2883xxxxx (PHYMXWRAP, USB_AON:
 * 4.8 us, 8.8 us cold, tb5-p2f-1) and the AOP GPIO block of the LSTX pins (the LSTX op took up to 6.2 us for two accesses) are slow;
 * the rest (PS words, the reconfig register: ~0.7 us) fast. A leaf: arithmetic only. */
static uint32_t pw_cost(void *ctx, uint64_t pa)
{
	(void)ctx;
	if ((pa >> 20) == 0x2883u || (g_tab[0].lstx_pa && (pa >> 20) == (g_tab[0].lstx_pa >> 20)) ||
	    (g_tab[1].lstx_pa && (pa >> 20) == (g_tab[1].lstx_pa >> 20)))
		return TBPWR_ACCESS_SLOW_US * g_hw.io.tpu;
	return TBPWR_ACCESS_FAST_US * g_hw.io.tpu;
}

static int pw_trylock(void *ctx)
{
	uint32_t free = 0;

	(void)ctx;
	return __atomic_compare_exchange_n(&g_lock, &free, 1u, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED);
}

static void pw_unlock(void *ctx)
{
	(void)ctx;
	__atomic_store_n(&g_lock, 0u, __ATOMIC_RELEASE);
}

int tbsvc_pwr_el2_trylock(void)
{
	return pw_trylock(0);
}

void tbsvc_pwr_el2_unlock(void)
{
	pw_unlock(0);
}

static void pw_irq_gate(void *ctx, unsigned port, int on)
{
	(void)ctx;
	tbsvc_irq_el2_gate(port, on);
}

static struct tbsvc_pwr_hw g_hw = {{0, pw_rd, pw_wr, pw_now, 1, pw_cost}, pw_trylock, pw_unlock, pw_irq_gate};



/* ---- table source (pre-launch) ---- */
static int src_rec(void *ctx, uint16_t id, uint64_t *ps, uint8_t *fl, uint16_t par[4])
{
	(void)ctx;
	return pmgr_ps_info_id(0, id, ps, fl, par) ? -1 : 0;
}

static int src_name(void *ctx, uint16_t id, char *buf, unsigned cap)
{
	struct pmgr_desc d;

	(void)ctx;
	if (pmgr_dev_describe(id, &d))
		return -1;
	snprintf(buf, cap, "%s", d.name);
	return 0;
}

static int src_rd(void *ctx, uint64_t pa, uint32_t *v)
{
	(void)ctx;
	if (!pa)
		return -1;
	*v = read32(pa);
	return 0;
}

static const struct tbp_src g_src = {0, src_rec, src_name, src_rd};

static void node_gates(const char *path, const uint32_t **g, unsigned *n, unsigned *npower)
{
	u32 len = 0, pl = 0;
	int off = adt_path_offset(adt, path);
	const void *p = off < 0 ? NULL : adt_getprop(adt, off, "clock-gates", &len);

	*g = p && len >= 4 ? p : NULL;
	*n = *g ? len / 4 : 0;
	if (npower)
		*npower = off >= 0 && adt_getprop(adt, off, "power-gates", &pl) ? pl / 4 : 0;
}

static int lstx_pin(unsigned acio, uint32_t *pin)
{
	char path[24];
	u32 len = 0;
	int off;
	const u32 *g;

	snprintf(path, sizeof path, "/arm-io/acio%u", acio);
	off = adt_path_offset(adt, path);
	g = off < 0 ? NULL : adt_getprop(adt, off, "gpio-lstx", &len);
	if (!g || len < 4)
		return 0;
	*pin = g[0];
	return 1;
}

static void build_port(unsigned port, struct tbp_port *t)
{
	struct tbp_in in;
	char path[32];
	int trace[8];
	u64 base = 0, size = 0;

	memset(&in, 0, sizeof in);
	in.port = port;
	snprintf(path, sizeof path, "/arm-io/atc-phy%u", port - 1);
	node_gates(path, &in.phy_g, &in.phy_n, NULL);
	snprintf(path, sizeof path, "/arm-io/acio%u", port - 1);
	node_gates(path, &in.acio_g, &in.acio_n, &in.acio_npower);
	node_gates("/arm-io/atc-phy0", &in.p1_g[0], &in.p1_n[0], NULL);
	node_gates("/arm-io/acio0", &in.p1_g[1], &in.p1_n[1], NULL);
	node_gates("/arm-io/apciec0", &in.p1_g[2], &in.p1_n[2], NULL);
	if (adt_path_offset_trace(adt, "/arm-io/aop-gpio0", trace) >= 0 && adt_get_reg(adt, trace, "reg", 0, &base, &size) >= 0) {
		in.gpio_base = base;
		in.gpio_size = size;
	}
	in.has_lstx = lstx_pin(port - 1, &in.lstx_pin);
	in.has_lstx0 = lstx_pin(0, &in.lstx0_pin);
	tbp_build(&g_src, &in, t);
}

/* one line per port (pre-launch print cost); the devices are in the monitor's `tbsvc` (init word, was-on, ownership per device) */
static void print_port(const struct tbp_port *t)
{
	printf("tbsvc: port%u %s why=%s%s%s ndev=%u lstx=0x%lx\n", t->port, t->why == TBP_OK ? "avail" : "refused", tbp_why_name(t->why),
	       t->why_dev[0] ? " dev=" : "", t->why_dev, t->ndev, (unsigned long)t->lstx_pa);
}

void tbsvc_pwr_el2_init(void)
{
	u64 frq = mrs(CNTFRQ_EL0);

	g_hw.io.tpu = (uint32_t)(frq / 1000000u) ? (uint32_t)(frq / 1000000u) : 1u;
	build_port(2, &g_tab[0]);
	build_port(3, &g_tab[1]);
	print_port(&g_tab[0]);
	print_port(&g_tab[1]);
	tbsvc_pwr_init(&g_pw, &g_hw, RECONFIG_REG, &g_tab[0], &g_tab[1]);
#ifdef TB_EDGE_P3
	g_pw.edge_port3 = 1; /* TB_EDGE_P3=1: port 3's reconfig edge (0x10 / busy 0x20, INFERRED) is served; without it port 3 EDGE answers E_NOSYS */
#endif
	tbsvc_register(tbsvc_el2_instance(), TBSVC_CALL_PWR, tbsvc_pwr_handler, &g_pw);
#ifdef OB_DCPX
	tbsvc_dpclk_el2_init(); /* the DP_CLK call (TB_SVC call 7): OB_DCPX + TB_SVC_PWR images only */
#endif
	__atomic_store_n(&g_ready, 1, __ATOMIC_RELEASE);
	printf("tbsvc: init ok port2=%s port3=%s edge_p3=%d tpu=%u budget_us=%u spin_us=%u cost_us=%u/%u calls=0\n", g_pw.p[0].avail ? "avail" : "refused",
	       g_pw.p[1].avail ? "avail" : "refused", g_pw.edge_port3, (unsigned)g_hw.io.tpu, TBPWR_CALL_BUDGET_US, TBPWR_SPIN_US, TBPWR_ACCESS_SLOW_US,
	       TBPWR_ACCESS_FAST_US);
}

void tbsvc_pwr_el2_park(const char *why)
{
	int r;

	if (!__atomic_load_n(&g_ready, __ATOMIC_ACQUIRE))
		return;
	tbsvc_irq_el2_park(); /* the forwarded TB lines masked and low before anything goes off (the DP event lines too) */
#ifdef OB_DCPX
	dcpx_el2_dp_clear(); /* and no DP event stays pending for a guest that is gone */
#endif
	tbsvc_hpm_el2_park(); /* the HPM chips' interrupt masks back, their controller bits clear */
	tbsvc_rc_el2_park(); /* the root complex gate first: ACIO off would lower the closure under it */
	if (!g_pw.p[0].avail && !g_pw.p[1].avail)
		return;
	r = tbsvc_pwr_park_all(&g_pw, PARK_WAIT_US);
	printf("tbsvc: park (%s): %s port2 acio=%d lstx=%u port3 acio=%d lstx=%u calls=%u\n", why,
	       r < 0 ? "lock held, skipped" : r ? "NOT all off" : "done", tbe_acio_state(&g_pw.p[0].eng), g_pw.p[0].lstx,
	       tbe_acio_state(&g_pw.p[1].eng), g_pw.p[1].lstx, g_pw.calls);
}

int tbsvc_pwr_el2_table(unsigned port, struct tbp_port *out)
{
	if (__atomic_load_n(&g_ready, __ATOMIC_ACQUIRE))
		return -1; /* after init the ADT walk from the debug core is not checked against the guest's ownership: refused */
	build_port(port, out);
	return 0;
}

int tbsvc_pwr_el2_snapshot(struct tbsvc_pwr *out)
{
	if (!__atomic_load_n(&g_ready, __ATOMIC_ACQUIRE))
		return -1;
	return tbsvc_pwr_snapshot(&g_pw, out);
}
