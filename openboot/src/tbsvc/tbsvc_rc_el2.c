/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* tbsvc_rc_el2.c: EL2 glue of TB_RC and of the page-0 trap of each TB root (apciec1 = port 2, apciec2 = port 3; see tbsvc_rc.h, tbsvc_pcie_p0.h). Pre-launch init reads the PMGR records and the ADT (prints
 * allowed). The HVC path (tbsvc_rc.c) and the trap are register accesses only: no print, no wait, no allocation. The trap runs on the faulting vCPU, one
 * emulated load or store per abort, under a one-word lock held for that access alone; the cost falls only on obtb's bring-up and teardown accesses. */
#include <string.h>
#include "../dbg/dbg_config.h"
#include "tbsvc_rc_el2.h"
#include "tbsvc_dart_el2.h"
#include "tbsvc_pcie_p0.h"
#include "tbsvc_el2.h"
#include "../adt.h"
#include "../el2_guest_cfg.h"
#include "../el2_mmio.h"
#include "../pmgr.h"
#include "../aic.h"
#include "../utils.h"
#include "../vx_lock.h"
#ifdef WLAN_BOOT
#include "../wlan_boot.h"
#include "../wlan_msi.h"
#endif

#define P0_SIZE TBP0_PAGE_SIZE
#define PS_VIRTUAL 0x10u

/* One root complex per TB port: [0] apciec1 (port 2), [1] apciec2 (port 3). apciec0 (port 1, the debug link) has no row: its gates and names only feed the
 * closure refusals below. Each row has its own TB_RC instance, page-0 trap, MSI block and counters; one registration serves both (tbrc_set). */
#define NROOT 2u
struct root {
	unsigned port, apciec;
	struct tbsvc_rc rc;
	struct tbp0_ctx ctx;
	uint64_t p0;
	int trap;  /* 1: the page is trapped and the context was accepted; 0: trapped, every access refused */
	int armed; /* the page is taken out of stage 2 (its address is known) */
	u32 lock;
	volatile int irq_armed;                          /* the MSI side is programmed: the pool's AIC vectors are unmasked and offered to tbsvc_rc_irq_event */
	volatile uint32_t irq_by_spi[TBRC_MAX_SPIS];      /* per frame SPI (index = spi - spi_base): events turned into guest SPIs, for the monitor */
	volatile uint64_t irq_fwd, irq_late;             /* events turned into guest SPIs; events of the pool that arrived while disarmed (left masked) */
};
static struct root g_root[NROOT] = {{.port = 2, .apciec = 1}, {.port = 3, .apciec = 2}};
static struct tbrc_set g_set;

static struct root *root_of(unsigned port)
{
	return port == 2 || port == 3 ? &g_root[port - 2] : NULL;
}

static uint32_t rc_rd(void *ctx, uint64_t pa)
{
	(void)ctx;
	return read32(pa);
}

static void rc_wr(void *ctx, uint64_t pa, uint32_t v)
{
	(void)ctx;
	write32(pa, v);
}

static uint64_t rc_now(void *ctx)
{
	(void)ctx;
	return mrs(CNTPCT_EL0);
}

static const u32 *gates(const char *path, unsigned *n)
{
	u32 len = 0;
	int off = adt_path_offset(adt, path);
	const u32 *p = off < 0 ? NULL : adt_getprop(adt, off, "clock-gates", &len);

	*n = p ? len / 4 : 0;
	return p;
}

static int is_port1_name(const char *n)
{
	return !strncmp(n, "ATC0_", 5) || !strncmp(n, "AUSB0_", 6);
}

/* the PS word of the gate and the PS words of its (virtual-skipping) ancestors; 0 or -1 */
static int collect(uint16_t id, unsigned depth, uint64_t *par, unsigned *npar, const u32 *p1, unsigned np1)
{
	uint16_t par_id[4];
	uint8_t fl;
	uint64_t ps;
	unsigned i, j;

	if (depth > 4 || pmgr_ps_info_id(0, id, &ps, &fl, par_id))
		return -1;
	for (j = 0; j < np1; j++)
		if ((p1[j] & 0xffff) == id)
			return -1; /* a port-1 gate in the closure */
	for (i = 0; i < 4; i++) {
		struct pmgr_desc d;
		uint64_t pps;
		uint8_t pfl;
		uint16_t pp[4];

		if (!par_id[i])
			continue;
		if (pmgr_dev_describe(par_id[i], &d) || is_port1_name(d.name) || pmgr_ps_info_id(0, par_id[i], &pps, &pfl, pp))
			return -1;
		if ((pfl & PS_VIRTUAL) || !pps) {
			if (collect(par_id[i], depth + 1, par, npar, p1, np1))
				return -1;
			continue;
		}
		for (j = 0; j < *npar && par[j] != pps; j++)
			;
		if (j == *npar) {
			if (*npar >= TBRC_MAX_PAR)
				return -1;
			par[(*npar)++] = pps;
		}
	}
	return 0;
}

/* E4: the pool's AIC vectors (TBRC_AIC_VEC0 + pool_base ...) masked / unmasked in as few register writes as the AIC's mask words allow (a 32-vector
 * pool aligned to 32 is one write); the same register formula as aic_mask_irq / aic_unmask_irq. */
static void rc_aic_pool(const struct root *rt, int unmask)
{
	uint32_t v, first, last, die, irq, cur_die = ~0u, cur_w = ~0u, bits = 0;

	if (!aic || !rt->rc.cfg.pool_count)
		return;
	first = TBRC_AIC_VEC0 + rt->rc.cfg.pool_base;
	last = first + rt->rc.cfg.pool_count;
	for (v = first; v <= last; v++) {
		if (v < last) {
			die = v / aic->max_irq;
			irq = v % aic->max_irq;
			if (die == cur_die && (irq >> 5) == cur_w) {
				bits |= 1u << (irq & 31);
				continue;
			}
		}
		if (bits) {
			if (unmask)
				write32(aic->base + aic->regs.mask_clr + cur_die * aic->intmaskclear_stride + 4 * cur_w, bits);
			else
				write32(aic->base + aic->regs.mask_set + cur_die * aic->intmaskset_stride + 4 * cur_w, bits);
		}
		if (v == last)
			break;
		cur_die = die;
		cur_w = irq >> 5;
		bits = 1u << (irq & 31);
	}
}

/* TB_RC through the dispatcher: the pure handler of the call's root, then the AIC side of MSI on / off (the root's vectors are unmasked only while its MSI
 * side is programmed) */
static int rc_call(struct tbsvc *s, void *hctx, const struct tbsvc_req *req, struct tbsvc_res *res)
{
	struct root *rt = root_of(req->port);
	int st;

	if (!rt || !g_set.root[req->port])
		return TBSVC_E_DENIED; /* no TB_RC for this port's root: nothing is touched */
	if (req->a[1] == TBRC_OP_IRQSTAT) {
		res->r[0] = rt->irq_armed;
		res->r[1] = __atomic_load_n(&rt->irq_fwd, __ATOMIC_RELAXED);
		res->r[2] = __atomic_load_n(&rt->irq_late, __ATOMIC_RELAXED);
		return TBSVC_OK;
	}
	st = tbrc_set_handler(s, hctx, req, res);

	if (st == TBSVC_OK && req->a[1] == TBRC_OP_MSI) {
		if (req->a[2]) {
			el2_vgic_aic_enable();
			rt->irq_armed = 1;
			rc_aic_pool(rt, 1);
		} else {
			rt->irq_armed = 0;
			rc_aic_pool(rt, 0);
		}
	}
	return st;
}

bool tbsvc_rc_irq_event(u32 ev)
{
	unsigned i;
	uint32_t k;

	if (!aic)
		return false;
	for (i = 0; i < NROOT; i++) {
		struct root *rt = &g_root[i];
		const struct tbrc_cfg *c = &rt->rc.cfg;

		if (!rt->rc.ready || !tbrc_event_spi(ev, aic->max_irq, c->pool_base, c->pool_count, c->spi_base, &k))
			continue;
		if (!rt->irq_armed) { /* a vector of the pool that fires while the MSI side is off: the read masked it, it stays masked */
			__atomic_fetch_add(&rt->irq_late, 1, __ATOMIC_RELAXED);
			return true;
		}
		if (k - c->spi_base < TBRC_MAX_SPIS)
			__atomic_fetch_add(&rt->irq_by_spi[k - c->spi_base], 1, __ATOMIC_RELAXED);
		el2_vgic_spi_pulse_now(k);                            /* the guest's SPI k (the root's line minus its block plus the frame base), edge */
		aic_unmask_irq(TBRC_AIC_VEC0 + c->pool_base + (k - c->spi_base)); /* the event read masked the vector */
		__atomic_fetch_add(&rt->irq_fwd, 1, __ATOMIC_RELAXED);
		return true;
	}
	return false;
}

int tbsvc_rc_el2_irqs(unsigned port, struct tbsvc_rc_irqs *o)
{
	const struct root *rt = root_of(port);
	unsigned i;

	if (!rt || !rt->rc.ready)
		return -1;
	o->armed = rt->irq_armed;
	o->fwd = __atomic_load_n(&rt->irq_fwd, __ATOMIC_RELAXED);
	o->late = __atomic_load_n(&rt->irq_late, __ATOMIC_RELAXED);
	o->line0 = rt->rc.cfg.pool_base;
	o->spi0 = rt->rc.cfg.spi_base;
	o->n = rt->rc.cfg.spi_count < TBRC_MAX_SPIS ? rt->rc.cfg.spi_count : TBRC_MAX_SPIS;
	for (i = 0; i < o->n; i++)
		o->by_spi[i] = __atomic_load_n(&rt->irq_by_spi[i], __ATOMIC_RELAXED);
	return 0;
}

/* the MSI plan (MSI-GENERIC, tbrc_msi_plan): one shared frame, one block of frame_count AIC lines per TB root, from the ADT's pools of all roots; the
 * ordinal of a root counts the roots with a pool below it */
static int msi_plan(const struct root *rt, int node, struct tbrc_cfg *cfg)
{
	uint32_t lowest = ~0u, nontb = 0, host = 0, frame_base = 0, frame_count = 0, blk = 0;
	unsigned nroots = 0, ord = 0, found = 0;
	char nm[40];
	u32 len = 0;
	const u32 *pv;
	unsigned root;

	for (root = 0; root < 8; root++) {
		const u32 *bv;
		int bn;

		snprintf(nm, sizeof nm, "/arm-io/apciec%u/pcic%u-bridge", root, root);
		bn = adt_path_offset(adt, nm);
		bv = bn < 0 ? NULL : adt_getprop(adt, bn, "msi-vector-base", &len);
		if (!bv || len < 4)
			continue;
		if (bv[0] < lowest)
			lowest = bv[0];
		if (root == rt->apciec) {
			found = 1;
			ord = nroots;
		}
		nroots++;
	}
	{ /* the non-TB host sharing the table (the Wi-Fi host apcie0): its lines end where the TB pools may begin */
		int an = adt_path_offset(adt, "/arm-io/apcie0");
		const u32 *av = an < 0 ? NULL : adt_getprop(adt, an, "#msi-vectors", &len);

		nontb = av && len >= 4 ? av[0] : 0;
	}
	pv = adt_getprop(adt, node, "#msi-vectors", &len);
	host = pv && len >= 4 ? pv[0] : 0;
#ifdef WLAN_BOOT
	frame_base = WLAN_BOOT_MSI_SPI_BASE;
	frame_count = WLAN_BOOT_MSI_SPI_COUNT;
#endif
	if (!nroots || !found || tbrc_msi_plan(frame_base, frame_count, lowest, host, nontb, ord, nroots, &blk))
		return -1;
	cfg->pool_base = blk;
	cfg->pool_count = frame_count;
	cfg->spi_base = frame_base;
	cfg->spi_count = frame_count;
	return 0;
}

static void root_init(struct root *rt, const u32 *p1[3], const unsigned np1[3])
{
	struct tbrc_ops ops = {0, rc_rd, rc_wr, rc_now, 1};
	struct tbrc_cfg cfg;
	const struct tbdart_cfg *dc = tbsvc_dart_el2_cfg(rt->port);
	int path[8], node, rc;
	uint64_t sz = 0;
	unsigned n, k;
	const u32 *g;
	u32 len = 0;
	uint64_t addr = 0;
	char why[64] = "", nm[32], gate_name[16];
	int bad = 0;

	ops.tpu = (uint32_t)(mrs(CNTFRQ_EL0) / 1000000u) ? (uint32_t)(mrs(CNTFRQ_EL0) / 1000000u) : 1u;
	memset(&cfg, 0, sizeof cfg);
	cfg.port = rt->port;
	snprintf(nm, sizeof nm, "/arm-io/apciec%u", rt->apciec);
	snprintf(gate_name, sizeof gate_name, "ATC%u_PCIE", rt->apciec);
	node = adt_path_offset_trace(adt, nm, path);
	if (node < 0 || adt_get_reg(adt, path, "reg", 2, &cfg.p0, &sz) || sz < P0_SIZE || adt_get_reg(adt, path, "reg", 7, &cfg.i2a, &sz)) {
		snprintf(why, sizeof why, "no apciec%u reg[2]/reg[7]", rt->apciec);
		bad = 1;
		cfg.p0 = 0;
	}
	rt->p0 = cfg.p0;
	if (!bad) { /* the gate: the one PS-word device named ATC<n>_PCIE of this root; the rest virtual, their ancestors with a word collected */
		g = gates(nm, &n);
		for (k = 0; k < n && !bad; k++) {
			struct pmgr_desc d;
			uint8_t fl;
			uint16_t pp[4];
			uint64_t gps;
			unsigned j;

			if ((g[k] >> 28) || pmgr_dev_describe((uint16_t)g[k], &d) || is_port1_name(d.name) || pmgr_ps_info_id(0, (uint16_t)g[k], &gps, &fl, pp)) {
				bad = 1;
				break;
			}
			for (j = 0; j < 3; j++)
				if (collect((uint16_t)g[k], 0, cfg.par_ps, &cfg.npar, p1[j], np1[j]))
					bad = 1;
			if ((fl & PS_VIRTUAL) || !gps)
				continue;
			if (strcmp(d.name, gate_name) || cfg.gate_ps) { /* exactly one word device, and it is the port's PCIE gate */
				snprintf(why, sizeof why, "gate %.15s is not the one %s", d.name, gate_name);
				bad = 1;
				break;
			}
			cfg.gate_ps = gps;
		}
		for (k = 0; k < cfg.npar; k++)
			if (cfg.par_ps[k] == cfg.gate_ps)
				bad = 1;
		if (bad && !why[0])
			snprintf(why, sizeof why, "gate closure refused");
	}
	if (!bad && msi_plan(rt, node, &cfg)) {
		snprintf(why, sizeof why, "no msi plan");
		bad = 1;
	}
#ifdef WLAN_BOOT
	addr = (uint64_t)WLAN_BOOT_MSI_FRAME_IPA + WLAN_MSI_SETSPI;
#endif
	cfg.msi_lo = (uint32_t)addr & 0xfffffff0u;
	cfg.msi_hi = (uint32_t)(addr >> 32) & 0x3ffu;
	/* the trap context: ADT tunables, the pool, the MSI words, the SIDs TB_DART binds */
	memset(&rt->ctx, 0, sizeof rt->ctx);
	rt->trap = 0;
	if (!bad && !dc) { /* no TB_DART for this root: no TB_RC either (PCIE on with the DART still in the guest's stage 2 would be fail-open) */
		snprintf(why, sizeof why, "no TB_DART for dart-apciec%u", rt->apciec);
		bad = 1;
	}
	if (!bad && dc) {
		const u32 *t = adt_getprop(adt, node, "apcie-config-tunables", &len);
		unsigned i;

		for (i = 0; t && i + 6 <= len / 4 && rt->ctx.ntun < TBP0_MAX_TUN; i += 6) {
			if (t[i + 1] != 4 || t[i + 3] || t[i + 5]) {
				bad = 1;
				break;
			}
			rt->ctx.tun[rt->ctx.ntun].off = t[i];
			rt->ctx.tun[rt->ctx.ntun].mask = t[i + 2];
			rt->ctx.tun[rt->ctx.ntun].value = t[i + 4];
			rt->ctx.ntun++;
		}
		tbdart_bindable(dc, rt->ctx.owned_sid);
		rt->ctx.s_i2a = dc->s_i2a;
		rt->ctx.pool_base = cfg.pool_base;
		rt->ctx.pool_count = cfg.pool_count;
		rt->ctx.spi_base = cfg.spi_base;
		rt->ctx.spi_count = cfg.spi_count;
		rt->ctx.msi_lo = cfg.msi_lo;
		rt->ctx.msi_hi = cfg.msi_hi;
		if (!bad && tbp0_ctx_check(&rt->ctx) == TBP0_OK)
			rt->trap = 1;
	}
	rt->armed = !!cfg.p0; /* the page is taken out of stage 2 whenever its address is known: a closed page refuses */
	rc = bad ? -1 : tbrc_init(&rt->rc, &ops, &cfg);
	if (!rc)
		g_set.root[rt->port] = &rt->rc;
	printf("tbsvc: rc: port%u apciec%u p0 0x%lx i2a 0x%lx gate ps 0x%lx npar %u lines %u+%u spi %u+%u msi %08x/%03x TB_RC %s trap %s%s%s\n", rt->port, rt->apciec,
	       (unsigned long)cfg.p0, (unsigned long)cfg.i2a, (unsigned long)cfg.gate_ps, cfg.npar, (unsigned)cfg.pool_base, (unsigned)cfg.pool_count, (unsigned)cfg.spi_base,
	       (unsigned)cfg.spi_count, (unsigned)cfg.msi_lo, (unsigned)cfg.msi_hi, rc ? "off" : "on", rt->trap ? "open (allowlist)" : "closed (all refused)", why[0] ? " why=" : "", why);
}

void tbsvc_rc_el2_init(void)
{
	const u32 *p1[3];
	unsigned np1[3], i, on = 0;

	/* port 1's closure (apciec0, atc-phy0, acio0): a gate of it in a root's closure refuses that root */
	p1[0] = gates("/arm-io/apciec0", &np1[0]);
	p1[1] = gates("/arm-io/atc-phy0", &np1[1]);
	p1[2] = gates("/arm-io/acio0", &np1[2]);
	for (i = 0; i < NROOT; i++) {
		root_init(&g_root[i], p1, np1);
		on += g_set.root[g_root[i].port] != NULL;
	}
	if (on)
		tbsvc_register(tbsvc_el2_instance(), TBSVC_CALL_RC, rc_call, &g_set);
}

/* the first mapped page of [base, base + size) in stage 2, or 0 */
static uint64_t first_mapped(struct el2_s2 *s, uint64_t base, uint64_t size)
{
	uint64_t a;

	for (a = base & ~0xfffULL; a < base + size; a += 0x1000)
		if (el2_s2_ipa_mapped(s, a))
			return a;
	return 0;
}

static int root_isolate(struct el2_s2 *s, struct root *rt)
{
	uint64_t dart, door, door_bytes, a, b = 0, sz = 0;
	int ok = 1, node, pathv[8];
	char dn[24], pn[24], path[40];

	snprintf(dn, sizeof dn, "dart-apciec%u", rt->apciec);
	snprintf(pn, sizeof pn, "apciec%u-piodma", rt->apciec);
	for (a = rt->p0 & ~0xfffULL; a < rt->p0 + P0_SIZE; a += 0x1000)
		if (el2_s2_unmap_page(s, a) < 0)
			ok = 0;
	tbsvc_dart_el2_ranges(rt->port, &dart, &door, &door_bytes);
	if (dart) {
		if (el2_s2_unmap_named(s, adt, dn, 1) == EL2_S2_ANS_FAILED)
			ok = 0;
		if (el2_s2_unmap_named(s, adt, pn, -1) == EL2_S2_ANS_FAILED)
			ok = 0;
		if (el2_s2_unmap_range(s, door, door_bytes) < 0) /* the doorbell table is EL2 heap: a page the guest could write is a page a dock device could re-map */
			ok = 0;
	}
	if (!ok) {
		printf("tbsvc: rc: port%u isolate: a page could not be unmapped, TB_DART INSTALL stays refused\n", rt->port);
		return -1;
	}
	a = first_mapped(s, rt->p0, P0_SIZE);
	if (a) {
		printf("tbsvc: rc: port%u isolate: page 0 page 0x%lx is still mapped in stage 2, TB_DART INSTALL stays refused\n", rt->port, (unsigned long)a);
		ok = 0;
	}
	if (dart) {
		snprintf(path, sizeof path, "/arm-io/%s", dn);
		node = adt_path_offset_trace(adt, path, pathv);
		if (node < 0 || adt_get_reg(adt, pathv, "reg", 0, &b, &sz)) {
			ok = 0;
		} else if ((a = first_mapped(s, b, sz))) {
			printf("tbsvc: rc: port%u isolate: %s page 0x%lx is still mapped in stage 2\n", rt->port, dn, (unsigned long)a);
			ok = 0;
		}
		if ((a = first_mapped(s, door, door_bytes))) {
			printf("tbsvc: rc: port%u isolate: doorbell table page 0x%lx is still mapped in stage 2\n", rt->port, (unsigned long)a);
			ok = 0;
		}
	}
	if (!ok) {
		rt->rc.no_isolation = 1;
		printf("tbsvc: rc: port%u isolate: TB_DART INSTALL and TB_RC PCIE on stay refused\n", rt->port);
		return -1;
	}
	tbsvc_dart_el2_set_isolated(rt->port, 1);
	printf("tbsvc: rc: port%u isolate: page 0 0x%lx, %s 0x%lx and the piodma windows are out of stage 2, doorbell table 0x%lx unmapped, TB_DART isolated=%d\n", rt->port,
	       (unsigned long)rt->p0, dn, (unsigned long)b, (unsigned long)door, dart ? 1 : 0);
	return 0;
}

int tbsvc_rc_el2_isolate(struct el2_s2 *s)
{
	unsigned i, armed = 0;
	int rc = 0;

	for (i = 0; i < NROOT; i++) {
		if (!g_root[i].armed)
			continue;
		armed++;
		if (root_isolate(s, &g_root[i]))
			rc = -1;
	}
	return armed ? rc : -1;
}

static struct root *root_of_ipa(u64 ipa)
{
	unsigned i;

	for (i = 0; i < NROOT; i++)
		if (g_root[i].armed && ipa >= g_root[i].p0 && ipa < g_root[i].p0 + P0_SIZE)
			return &g_root[i];
	return NULL;
}

bool tbsvc_p0_ipa(u64 ipa)
{
	return root_of_ipa(ipa) != NULL;
}

enum el2_vgic_abort_result tbsvc_p0_handle_dabort(struct el2_frame *f)
{
	struct el2_mmio_access acc;
	struct root *rt;
	u64 ipa, val = 0;
	u32 off, old = 0;
	int rc;

	if (!g_root[0].armed && !g_root[1].armed)
		return EL2_VGIC_NOT_MINE;
	if (!el2_abort_ipa(f, &ipa))
		return EL2_VGIC_GUEST_FAULT; /* the stage-1 fault belongs to the guest */
	rt = root_of_ipa(ipa);
	if (!rt)
		return EL2_VGIC_NOT_MINE;
	if (!el2_mmio_decode(f->esr, &acc))
		return EL2_VGIC_GUEST_FAULT; /* a page-0 access EL2 cannot decode (ISV=0) is the guest's fault, never an EL2 fatal */
	off = (u32)(ipa - rt->p0);
	if (acc.write)
		val = acc.rt == 31 ? 0 : f->x[acc.rt] & (acc.size >= 8 ? ~0ULL : (1ULL << (8 * acc.size)) - 1);
	vx_lock(&rt->lock);
	if (!rt->trap) {
		rc = TBP0_E_CTX;
	} else if (!acc.write) {
		rc = tbp0_check(&rt->ctx, off, acc.size, 0, 0, 0);
		if (!rc)
			val = read32(rt->p0 + off);
	} else {
		if (acc.size == 4 && !(off & 3))
			old = read32(rt->p0 + off);
		rc = tbp0_check(&rt->ctx, off, acc.size, 1, old, (u32)val);
		if (!rc && tbp0_needs_dart(off, (u32)val) && !(tbsvc_el2_instance()->state[rt->port] & TBSVC_PRE_DART_UP))
			rc = TBP0_E_VALUE; /* the streams do not hold the guest table yet */
		if (!rc)
			write32(rt->p0 + off, (u32)val);
	}
	if (rc) {
		rt->rc.p0_refused++;
		rt->rc.p0_last_off = off;
		rt->rc.p0_last_rc = rc;
		val = ~0ULL; /* a refused read reads all ones, a refused write is dropped */
	} else {
		rt->rc.p0_ok++;
	}
	vx_unlock(&rt->lock);
	if (!acc.write && acc.rt != 31)
		f->x[acc.rt] = el2_mmio_extend(val, acc.size, acc.sign_extend, acc.wide);
	f->elr = el2_resume_elr(f->esr, f->elr);
	return EL2_VGIC_EMULATED;
}

/* a call of one of ours through the dispatcher (the guest is gone: no lock, a short bounded retry on PENDING) */
static int park_call(unsigned port, unsigned call, unsigned op, unsigned arg)
{
	uint64_t a[4] = {port, op, arg, 0}, r[4];
	u64 end = mrs(CNTPCT_EL0) + mrs(CNTFRQ_EL0) / 20; /* 50 ms */
	int64_t st;

	do {
		st = tbsvc_dispatch(tbsvc_el2_instance(), TBSVC_FID(call), a, r);
	} while ((st == TBSVC_PENDING || st == TBSVC_E_TIMEOUT) && mrs(CNTPCT_EL0) < end);
	return (int)st;
}

void tbsvc_rc_el2_park(void)
{
	unsigned i;
	int m, d, g;

	for (i = 0; i < NROOT; i++) {
		struct root *rt = &g_root[i];

		if (!rt->rc.ready || (!rt->rc.gate_on && !rt->rc.msi_on && rt->rc.phase == TBRC_P_IDLE))
			continue;
		m = park_call(rt->port, TBSVC_CALL_RC, TBRC_OP_MSI, 0);
		d = park_call(rt->port, TBSVC_CALL_DART, 2 /* TBDART_OP_REMOVE */, 0);
		g = park_call(rt->port, TBSVC_CALL_RC, TBRC_OP_PCIE, 0);
		printf("tbsvc: rc: port%u park: msi clear %d, dart remove %d, gate off %d (gate_on=%d)\n", rt->port, m, d, g, rt->rc.gate_on);
	}
}
