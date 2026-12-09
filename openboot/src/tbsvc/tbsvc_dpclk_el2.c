/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* tbsvc_dpclk_el2.c: EL2 glue of the DP_CLK call (OB_DCPX=1 + TB_SVC_PWR=1 only): the per-port cfg from the ADT row check, the raw register
 * access (after tbsvc_dpclk.c's allow check), CNTPCT, the per-port try-lock and the registration. The callbacks are leaves: one MMIO access,
 * a counter read, one atomic or a published-word read. Nothing on the call path prints, waits or allocates (check_mtp_quiet.sh walks it).
 * Writes, all volatile: ClkGenSOC DP0 source word and the CFG_BLK pixel-clock switch of atc1 / atc2, only through the dpclk table. */
#include "../dbg/dbg_config.h"
#include "tbsvc_dpclk_el2.h"
#include "tbsvc_pwr_el2.h"
#include "tbsvc_el2.h"
#include "../adt.h"
#include "../utils.h"
#include "dcpx/dcpx_el2.h"

static struct tbsvc_dpclk g_dc;
static uint32_t g_dc_lock[2]; /* per port: 0 free, 1 held; a try-lock, never spun on */
static uint32_t g_tpu = 1;    /* CNTPCT ticks per microsecond */
static int g_dc_ready;

static uint32_t dc_hw_rd(void *ctx, uint64_t pa)
{
	(void)ctx;
	return read32(pa);
}

static void dc_hw_wr(void *ctx, uint64_t pa, uint32_t v)
{
	(void)ctx;
	write32(pa, v);
}

static uint64_t dc_hw_now(void *ctx)
{
	(void)ctx;
	return mrs(CNTPCT_EL0) / g_tpu;
}

static int dc_hw_trylock(void *ctx, unsigned port)
{
	uint32_t free = 0;

	(void)ctx;
	return __atomic_compare_exchange_n(&g_dc_lock[port - 2], &free, 1u, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED);
}

static void dc_hw_unlock(void *ctx, unsigned port)
{
	(void)ctx;
	__atomic_store_n(&g_dc_lock[port - 2], 0u, __ATOMIC_RELEASE);
}

static int dc_hw_pwr_trylock(void *ctx)
{
	(void)ctx;
	return tbsvc_pwr_el2_trylock();
}

static void dc_hw_pwr_unlock(void *ctx)
{
	(void)ctx;
	tbsvc_pwr_el2_unlock();
}

static int dc_hw_bound(void *ctx, unsigned port, unsigned k)
{
	(void)ctx;
	return dcpx_el2_dpx_bound(port, k);
}

static const struct tbsvc_dpclk_hw g_dc_hw = {0, dc_hw_rd, dc_hw_wr, dc_hw_now, dc_hw_trylock, dc_hw_unlock, dc_hw_pwr_trylock, dc_hw_pwr_unlock, dc_hw_bound};

void tbsvc_dpclk_el2_init(void)
{
	u64 frq = mrs(CNTFRQ_EL0);
	unsigned port;

	g_tpu = (uint32_t)(frq / 1000000u) ? (uint32_t)(frq / 1000000u) : 1u;
	tbsvc_dpclk_init(&g_dc, &g_dc_hw);
	for (port = 2; port <= 3; port++) {
		struct tb_pclk_cfg cfg;
		char path[32];
		int trace[8];
		u64 base = 0, size = 0;

		tbsvc_dpclk_cfg(port, &cfg);
		snprintf(path, sizeof path, "/arm-io/atc-phy%u", port - 1);
		if (adt_path_offset_trace(adt, path, trace) < 0 || adt_get_reg(adt, trace, "reg", 39, &base, &size) < 0) {
			printf("tbsvc: dpclk: port%u refused: no reg row 39 in %s\n", port, path);
			continue;
		}
		if (base != cfg.cfgblk) {
			printf("tbsvc: dpclk: port%u refused: %s row 39 = 0x%lx, the table has 0x%lx\n", port, path, (unsigned long)base,
			       (unsigned long)cfg.cfgblk);
			continue;
		}
		tbsvc_dpclk_enable(&g_dc, port, &cfg);
		printf("tbsvc: dpclk: port%u avail cfgblk=0x%lx\n", port, (unsigned long)cfg.cfgblk);
	}
	tbsvc_register(tbsvc_el2_instance(), TBSVC_CALL_DPCLK, tbsvc_dpclk_handler, &g_dc);
	__atomic_store_n(&g_dc_ready, 1, __ATOMIC_RELEASE);
}

int tbsvc_dpclk_el2_snapshot(struct tbsvc_dpclk *out)
{
	if (!__atomic_load_n(&g_dc_ready, __ATOMIC_ACQUIRE))
		return -1;
	*out = g_dc;
	return 0;
}
