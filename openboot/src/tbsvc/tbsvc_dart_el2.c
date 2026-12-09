/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* tbsvc_dart_el2.c: EL2 glue of TB_DART (see tbsvc_dart.h). init runs pre-launch on the main core: it finds dart-apciec1 and dart-apciec2, takes the TTBR of usbpt's
 * identity table (the same table the passed USB DARTs use, so no second table and no new way out), builds the one-page doorbell table for the
 * INTR2AXI stream (shared by the roots), and registers one handler for both (tbdart_set). The HVC path is register accesses only (tbsvc_dart.c). The guest can INSTALL only after the launch
 * code has taken the DART page and the tables out of its stage 2 and set `isolated` (tbsvc_dart_el2_isolated). */
#include "../dbg/dbg_config.h"
#include <string.h>
#include "tbsvc_dart_el2.h"
#include "tbsvc_el2.h"
#include "../adt.h"
#ifdef USBPT
#include "../el2_usbpt.h"
#endif
#include <malloc.h>
#include "../memory.h"
#include "../usbpt_dart.h"
#include "../utils.h"
#include "tb_pcie_soc.h"

/* one DART per TB root: [0] dart-apciec1 (port 2), [1] dart-apciec2 (port 3); dart-apciec0 (port 1) is never looked up */
#define NDART 2u
static struct tbsvc_dart g_dart[NDART];
static struct tbdart_set g_set;
static u64 g_base[NDART], g_door_pa, g_door_bytes;

static uint32_t d_rd(void *ctx, uint32_t off)
{
	return read32(*(const u64 *)ctx + off);
}

static void d_wr(void *ctx, uint32_t off, uint32_t v)
{
	write32(*(const u64 *)ctx + off, v);
}

static int idx_of(unsigned port)
{
	return port == 2 || port == 3 ? (int)port - 2 : -1;
}

#ifdef USBPT
void tbsvc_dart_el2_init(void)
{
	struct tbdart_cfg cfg;
	struct usbpt_dart_plan p;
	int path[8], node;
	u64 tpa, tused, sz = 0;
	void *door;
	unsigned i, served = 0;
	int rc;
	char nm[32];

	if (!el2_usbpt_table_built(&tpa, &tused)) {
		printf("tbsvc: dart: no guest identity table (USBPT not built), TB_DART off\n");
		return;
	}
	/* one doorbell table for every root: INTR2AXI of each root writes the same AIC doorbell page (one 16 KiB page covers data 0..511) */
	if (usbpt_dart_plan(TBP_SOC_DOORBELL_PAGE, USBPT_DART_PAGE, NULL, 0, &p)) {
		printf("tbsvc: dart: doorbell plan refused, TB_DART off\n");
		return;
	}
	door = memalign(USBPT_DART_PAGE, p.bytes);
	if (!door) {
		printf("tbsvc: dart: no memory for the doorbell table, TB_DART off\n");
		return;
	}
	g_door_pa = (u64)(uintptr_t)door;
	g_door_bytes = p.bytes;
	if (usbpt_dart_build(&p, NULL, 0, door, p.bytes, g_door_pa)) {
		printf("tbsvc: dart: doorbell table not built, TB_DART off\n");
		g_door_pa = g_door_bytes = 0;
		return;
	}
	dc_civac_range(door, p.bytes);
	sysop("dsb sy");
	for (i = 0; i < NDART; i++) {
		unsigned port = i + 2;
		struct tbdart_ops ops = {&g_base[i], d_rd, d_wr};

		snprintf(nm, sizeof nm, "/arm-io/dart-apciec%u", port - 1);
		node = adt_path_offset_trace(adt, nm, path);
		if (node < 0 || adt_get_reg(adt, path, "reg", 0, &g_base[i], &sz) || !sz) {
			g_base[i] = 0;
			printf("tbsvc: dart: port%u: no %s in the ADT, TB_DART off for it\n", port, nm + 8);
			continue;
		}
		memset(&cfg, 0, sizeof cfg);
		cfg.port = port;
		cfg.ttbr_guest = usbpt_dart_ttbr(tpa);
		cfg.ttbr_door = usbpt_dart_ttbr(g_door_pa);
		cfg.owned[0] = TBP_SOC_OWNED_SIDS;
		cfg.s_i2a = TBP_SOC_S_I2A;
		cfg.isolated = 0; /* until the launch code has taken the DART and the tables out of stage 2 */
		rc = tbdart_init(&g_dart[i], &ops, &cfg);
		if (rc) {
			printf("tbsvc: dart: port%u: config refused (%d), TB_DART off for it\n", port, rc);
			continue;
		}
		g_set.dart[port] = &g_dart[i];
		served++;
		printf("tbsvc: dart: port%u %s 0x%lx guest table 0x%lx (%lu bytes) doorbell table 0x%lx sid %u owned 0x%x isolated=0\n", port, nm + 8, (unsigned long)g_base[i],
		       (unsigned long)tpa, (unsigned long)tused, (unsigned long)g_door_pa, (unsigned)cfg.s_i2a, (unsigned)cfg.owned[0]);
	}
	if (served)
		tbsvc_register(tbsvc_el2_instance(), TBSVC_CALL_DART, tbdart_set_handler, &g_set);
}
#else
void tbsvc_dart_el2_init(void)
{
	printf("tbsvc: dart: image without USBPT (no guest identity table), TB_DART off\n");
}
#endif

void tbsvc_dart_el2_set_isolated(unsigned port, int on)
{
	int i = idx_of(port);

	if (i >= 0 && g_dart[i].ready)
		g_dart[i].cfg.isolated = on ? 1 : 0;
}

const struct tbdart_cfg *tbsvc_dart_el2_cfg(unsigned port)
{
	int i = idx_of(port);

	return i >= 0 && g_dart[i].ready ? &g_dart[i].cfg : NULL;
}

void tbsvc_dart_el2_ranges(unsigned port, uint64_t *dart_base, uint64_t *door, uint64_t *door_bytes)
{
	int i = idx_of(port);
	int on = i >= 0 && g_dart[i].ready;

	*dart_base = on ? g_base[i] : 0;
	*door = on ? g_door_pa : 0;
	*door_bytes = on ? g_door_bytes : 0;
}
