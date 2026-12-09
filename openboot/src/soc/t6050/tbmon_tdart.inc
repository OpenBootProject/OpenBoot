/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* tbmon_tdart.inc: `tb tdart <port> <op>` (TB_MON_WRITE=1 builds), included by tbmon_w.c after tbmon_dmsi.inc. It runs the same pure code the EL2 TB_DART
 * handler runs (tbsvc_dart.c) and the pure page-0 allowlist (tbsvc_pcie_p0.c) against the real dart-apciec1 and root port, with the monitor's guarded
 * accessors (so a call is slower here than the guest's HVC at EL2: an upper bound). Port 2 only. Volatile writes only. Run after `tb pcie 2`.
 * op 1  INSTALL until done: calls, longest call, total, accesses, audit. The guest table is an identity table over a 64 MiB window around the monitor's
 *       DMA area (no holes: lab only), the doorbell table maps TBP_SOC_DOORBELL_PAGE.
 * op 2  REMOVE until done.
 * op 3  STATUS and a dump of the streams 0, 1, 2, 253, 254, 255 and how many streams read closed.
 * op 4  end to end, after `tb pcidev 2` and op 1: EL2-style programming of RID2SID[1], MSICFG, MSIADDR and the pool's MSI table through tbp0_check (refusals are
 *       counted and must be 0), then the xHCI No-Op with its structures at their physical address (identity table) and one MSI to the wlan frame doorbell
 *       through stream 255 (Form A); reports whether the AIC input rose.
 * op 6  TB_RC (the pure code the EL2 handler runs): PCIE on (the gate is already on from `tb pcie`: no write), then MSI program (i2a, MSIADDR, the pool's table, MSICFG,
 *       after TB_DART and with the port enabled; run `tb pcie 2 2` so the monitor leaves the INTR2AXI enable to it), then the xHCI No-Op and one MSI as op 4, with the
 *       guest-side page-0 writes (RID2SID, the same MSI words) judged by tbp0_check, then MSI clear. Reports seen / refusals / the TB_RC counters.
 * op 5  refusal probes of tbp0_check against the same context (RID2SID to SID 0, 253, 255, 3; MSIADDR other; table index outside the pool): all must be refused.
 */
#include "../../tbsvc/tbsvc_dart.h"
#include "../../tbsvc/tbsvc_rc.h"
#include "../../tbsvc/tbsvc_pcie_p0.h"
#include "../../usbpt_dart.h"
#include "tb_pcie_soc.h"

static struct tbsvc td_svc;
static struct tbsvc_dart td_d;
static int td_on;
static uint64_t td_base;
static void *td_gt, *td_dt;
static uint64_t td_gt_bytes, td_dt_bytes;
static struct tbp0_ctx td_ctx;
static struct tbsvc_rc td_rc;
static int td_rc_on;

static uint32_t td_rd(void *ctx, uint32_t off)
{
	(void)ctx;
	return t_read32(NULL, td_base + off);
}

static void td_wr(void *ctx, uint32_t off, uint32_t v)
{
	(void)ctx;
	w32(td_base + off, v);
}

static uint32_t trc_rd(void *ctx, uint64_t pa)
{
	(void)ctx;
	return t_read32(NULL, pa);
}

static void trc_wr(void *ctx, uint64_t pa, uint32_t v)
{
	(void)ctx;
	w32(pa, v);
}

static uint64_t trc_now(void *ctx)
{
	(void)ctx;
	return get_ticks();
}

static int td_rc_setup(unsigned port)
{
	struct tbrc_ops ops = {0, trc_rd, trc_wr, trc_now, 1};
	struct tbrc_cfg cfg;
	char path[24];
	int pathv[8], node, pn;
	u32 len = 0;
	const uint32_t *g, *pv;
	unsigned n = 0, k, i;
	uint64_t sz;

	if (td_rc_on)
		return 0;
	memset(&cfg, 0, sizeof cfg);
	snprintf(path, sizeof path, "/arm-io/apciec%u", port - 1);
	node = adt_path_offset_trace(adt, path, pathv);
	if (node < 0 || adt_get_reg(adt, pathv, "reg", 2, &cfg.p0, &sz) || adt_get_reg(adt, pathv, "reg", 7, &cfg.i2a, &sz))
		return -1;
	g = adt_getprop(adt, node, "clock-gates", &len);
	n = g ? len / 4 : 0;
	for (k = 0; k < n; k++) {
		uint64_t ps;
		uint8_t fl;
		uint16_t par[4];

		if (pmgr_ps_info_id(0, (uint16_t)g[k], &ps, &fl, par))
			return -2;
		for (i = 0; i < 4; i++) {
			uint64_t pps;
			uint8_t pfl;
			uint16_t pp[4];

			if (par[i] && !pmgr_ps_info_id(0, par[i], &pps, &pfl, pp) && pps && !(pfl & 0x10) && cfg.npar < TBRC_MAX_PAR)
				cfg.par_ps[cfg.npar++] = pps;
		}
		if (ps && !(fl & 0x10) && !cfg.gate_ps)
			cfg.gate_ps = ps;
	}
	pn = adt_path_offset(adt, "/arm-io/apciec1/pcic1-bridge");
	pv = pn < 0 ? NULL : adt_getprop(adt, pn, "msi-vector-base", &len);
	if (!pv)
		return -3;
	cfg.pool_base = pv[0];
	pv = adt_getprop(adt, pn, "#msi-vectors", &len);
	cfg.pool_count = pv ? pv[0] : 0;
	cfg.msi_lo = (uint32_t)DM_WLAN_F & 0xfffffff0u;
	cfg.msi_hi = (uint32_t)(DM_WLAN_F >> 32) & 0x3ffu;
	ops.tpu = (uint32_t)(mrs(CNTFRQ_EL0) / 1000000u);
	if (tbrc_init(&td_rc, &ops, &cfg))
		return -4;
	td_rc_on = 1;
	tw("TBMON tdart: rc gate ps 0x%lx npar %u pool %u+%u p0 0x%lx i2a 0x%lx", (unsigned long)cfg.gate_ps, cfg.npar, (unsigned)cfg.pool_base, (unsigned)cfg.pool_count, (unsigned long)cfg.p0, (unsigned long)cfg.i2a);
	return 0;
}

static int td_rc_call(unsigned op, unsigned arg, unsigned long *ns)
{
	struct tbsvc_req rq;
	struct tbsvc_res rs = {{0, 0, 0}};
	u64 t0;
	int st;

	memset(&rq, 0, sizeof rq);
	rq.call = TBSVC_CALL_RC;
	rq.port = 2;
	rq.a[0] = 2;
	rq.a[1] = op;
	rq.a[2] = arg;
	t0 = get_ticks();
	st = tbrc_handler(&td_svc, &td_rc, &rq, &rs);
	*ns = t_ns(get_ticks() - t0);
	return st;
}

static void td_free(void)
{
	td_rc_on = 0;
	free(td_gt);
	free(td_dt);
	td_gt = td_dt = NULL;
	td_on = 0;
}

/* one call; returns the status, *ns = the time of the call */
static int td_call(unsigned port, unsigned op, unsigned long *ns, uint64_t res[3])
{
	struct tbsvc_req rq;
	struct tbsvc_res rs = {{0, 0, 0}};
	u64 t0;
	int st;

	memset(&rq, 0, sizeof rq);
	rq.call = TBSVC_CALL_DART;
	rq.port = port;
	rq.a[0] = port;
	rq.a[1] = op;
	t0 = get_ticks();
	st = tbdart_handler(&td_svc, &td_d, &rq, &rs);
	*ns = t_ns(get_ticks() - t0);
	res[0] = rs.r[0];
	res[1] = rs.r[1];
	res[2] = rs.r[2];
	return st;
}

static int td_run(unsigned port, unsigned op, const char *name)
{
	unsigned calls = 0;
	unsigned long ns, max_ns = 0, sum_ns = 0;
	uint64_t res[3];
	int st;
	u64 t0 = get_ticks();

	do {
		st = td_call(port, op, &ns, res);
		calls++;
		sum_ns += ns;
		if (ns > max_ns)
			max_ns = ns;
	} while (st == TBSVC_PENDING && calls < 200 && !T.fault);
	tw("TBMON tdart: %s st=%d calls=%u max_call_ns=%lu sum_call_ns=%lu total_us=%lu accesses=%u call_max_acc=%u flags=0x%lx phase=%lu fault=0x%lx", name, st, calls, max_ns, sum_ns,
	   us_since(t0), (unsigned)td_d.accesses, (unsigned)td_d.call_max, (unsigned long)res[0], (unsigned long)res[1], (unsigned long)T.fault);
	return st;
}

static int td_setup(unsigned port)
{
	struct usbpt_dart_plan p;
	struct tbdart_cfg cfg;
	struct tbdart_ops ops = {0, td_rd, td_wr};
	int pathv[8], node;
	uint64_t sz = 0, anchor;
	void *probe;

	if (td_on)
		return 0;
	node = adt_path_offset_trace(adt, "/arm-io/dart-apciec1", pathv);
	if (node < 0 || adt_get_reg(adt, pathv, "reg", 0, &td_base, &sz) || !sz)
		return -1;
	probe = PD[port - 2].data ? PD[port - 2].data : memalign(H5_SZ, H5_SZ);
	if (!probe)
		return -2;
	anchor = (uint64_t)probe & ~((64ULL << 20) - 1); /* two 32 MiB chunks: the DMA area is inside whatever the heap block is */
	if (!PD[port - 2].data)
		free(probe);
	if (usbpt_dart_plan(anchor, 64ULL << 20, NULL, 0, &p))
		return -3;
	td_gt = memalign(USBPT_DART_PAGE, p.bytes);
	td_gt_bytes = p.bytes;
	if (!td_gt || usbpt_dart_build(&p, NULL, 0, td_gt, p.bytes, (uint64_t)td_gt))
		return -4;
	dc_civac_range(td_gt, p.bytes);
	if (usbpt_dart_plan(TBP_SOC_DOORBELL_PAGE, USBPT_DART_PAGE, NULL, 0, &p))
		return -5;
	td_dt = memalign(USBPT_DART_PAGE, p.bytes);
	td_dt_bytes = p.bytes;
	if (!td_dt || usbpt_dart_build(&p, NULL, 0, td_dt, p.bytes, (uint64_t)td_dt))
		return -6;
	dc_civac_range(td_dt, p.bytes);
	sysop("dsb sy");
	memset(&cfg, 0, sizeof cfg);
	cfg.ttbr_guest = usbpt_dart_ttbr((uint64_t)td_gt);
	cfg.ttbr_door = usbpt_dart_ttbr((uint64_t)td_dt);
	cfg.owned[0] = TBP_SOC_OWNED_SIDS;
	cfg.s_i2a = TBP_SOC_S_I2A;
	cfg.isolated = 1; /* the monitor has no guest */
	if (tbdart_init(&td_d, &ops, &cfg))
		return -7;
	memset(&td_svc, 0, sizeof td_svc);
	td_on = 1;
	tw("TBMON tdart: window 0x%lx guest table 0x%lx (%lu bytes) door table 0x%lx dart 0x%lx", (unsigned long)anchor, (unsigned long)td_gt, (unsigned long)td_gt_bytes, (unsigned long)td_dt,
	   (unsigned long)td_base);
	return 0;
}

/* the page-0 context of port 2: ADT tunables, the pool, the shared frame doorbell, the SIDs TB_DART bound */
static int td_ctx_build(unsigned port, uint64_t addr)
{
	char path[24];
	int pathv[8], node;
	u32 len = 0;
	const uint32_t *p;
	unsigned i;

	memset(&td_ctx, 0, sizeof td_ctx);
	snprintf(path, sizeof path, "/arm-io/apciec%u", port - 1);
	node = adt_path_offset_trace(adt, path, pathv);
	p = node < 0 ? NULL : adt_getprop(adt, node, "apcie-config-tunables", &len);
	for (i = 0; p && i + 6 <= len / 4 && td_ctx.ntun < TBP0_MAX_TUN; i += 6) {
		if (p[i + 1] != 4 || p[i + 3] || p[i + 5])
			return -1;
		td_ctx.tun[td_ctx.ntun].off = p[i];
		td_ctx.tun[td_ctx.ntun].mask = p[i + 2];
		td_ctx.tun[td_ctx.ntun].value = p[i + 4];
		td_ctx.ntun++;
	}
	tbdart_bindable(&td_d.cfg, td_ctx.owned_sid);
	td_ctx.s_i2a = td_d.cfg.s_i2a;
	td_ctx.pool_base = 0xa0;
	td_ctx.pool_count = 0x20;
	td_ctx.msi_lo = (uint32_t)addr & 0xfffffff0u;
	td_ctx.msi_hi = (uint32_t)(addr >> 32) & 0x3ffu;
	return tbp0_ctx_check(&td_ctx);
}

static unsigned td_refused, td_ok;

/* a page-0 write the way the EL2 trap does it: old value read, rule applied, then the store */
static int td_p0w(uint64_t pc, uint32_t off, uint32_t v)
{
	uint32_t old = t_read32(NULL, pc + off);
	int rc = tbp0_check(&td_ctx, off, 4, 1, old, v);

	if (rc) {
		td_refused++;
		tw("TBMON tdart: page-0 write 0x%x=0x%08x refused rc=%d", off, (unsigned)v, rc);
		return rc;
	}
	td_ok++;
	w32(pc + off, v);
	return 0;
}

static void td_dump(void)
{
	static const unsigned s[] = {0, 1, 2, 253, 254, 255};
	unsigned i, closed = 0;

	for (i = 0; i < 256; i++)
		if ((t_read32(NULL, td_base + TBDART_OFF_TCR + 4 * i) & 7u) == 1u && !t_read32(NULL, td_base + TBDART_OFF_TTBR + 4 * i))
			closed++;
	for (i = 0; i < sizeof s / sizeof s[0]; i++)
		tw("TBMON tdart: sid %u tcr=%08x ttbr=%08x", s[i], (unsigned)t_read32(NULL, td_base + TBDART_OFF_TCR + 4 * s[i]), (unsigned)t_read32(NULL, td_base + TBDART_OFF_TTBR + 4 * s[i]));
	tw("TBMON tdart: closed=%u/256 ens=%08x %08x ... %08x prot=%08x p3=%08x tlb=%08x err=%08x", closed, (unsigned)t_read32(NULL, td_base + TBDART_OFF_ENSTREAM),
	   (unsigned)t_read32(NULL, td_base + TBDART_OFF_ENSTREAM + 4), (unsigned)t_read32(NULL, td_base + TBDART_OFF_ENSTREAM + 28), (unsigned)t_read32(NULL, td_base + TBDART_OFF_PROTECT),
	   (unsigned)t_read32(NULL, td_base + TBDART_OFF_PARAMS3), (unsigned)t_read32(NULL, td_base + TBDART_OFF_TLBCMD), (unsigned)t_read32(NULL, td_base + 0x40));
}

static void td_down(unsigned port)
{
	if (!td_on)
		return;
	if (td_d.phase != TBDART_IDLE)
		(void)td_run(port, TBDART_OP_REMOVE, "remove (tb off)");
	td_free();
}

static void cmd_tdart(unsigned port)
{
	unsigned op = arg_mask;
	uint64_t res[3];
	unsigned long ns;
	int r, st;

	if (!port_ok(port, "TDART"))
		return;
	reset_run();
	set_step("tdart");
	if (port != 2 || !pc_base[port - 2]) {
		tfinal("TBV TDART FAIL stage=state (port 2 only, after tb pcie 2)");
		return;
	}
	if ((r = td_setup(port))) {
		tfinal("TBV TDART FAIL stage=setup r=%d", r);
		return;
	}
	switch (op) {
	case 1:
		st = td_run(port, TBDART_OP_INSTALL, "install");
		td_dump();
		tfinal("TBV TDART INSTALL %s st=%d phase=%u accesses=%u call_max=%u pre=0x%x fault=0x%lx", st == TBSVC_OK && td_d.phase == TBDART_UP ? "PASS" : "FAIL", st, td_d.phase,
		       (unsigned)td_d.accesses, (unsigned)td_d.call_max, (unsigned)(td_svc.state[2]), (unsigned long)T.fault);
		break;
	case 2:
		st = td_run(port, TBDART_OP_REMOVE, "remove");
		td_dump();
		tfinal("TBV TDART REMOVE %s st=%d phase=%u pre=0x%x fault=0x%lx", st == TBSVC_OK && td_d.phase == TBDART_IDLE ? "PASS" : "FAIL", st, td_d.phase, (unsigned)td_svc.state[2],
		       (unsigned long)T.fault);
		break;
	case 3:
		st = td_call(port, TBDART_OP_STATUS, &ns, res);
		td_dump();
		tfinal("TBV TDART STATUS st=%d flags=0x%lx phase=%lu ns=%lu fault=0x%lx", st, (unsigned long)res[0], (unsigned long)res[1], ns, (unsigned long)T.fault);
		break;
	case 4: {
		struct pdctx *c = &PD[port - 2];
		uint64_t pc = c->pc, ecam = pc_ecam[port - 2], xc = ecam_at(ecam, 4, 0, 0);
		const unsigned d = 167;
		uint64_t addr = DM_WLAN_F;
		struct dmr rr;
		uint32_t detail[8] = {0}, is0, is1, hw = 0;
		unsigned k, vec = 0x720u + d;
		int first, rc;

		if (td_d.phase != TBDART_UP || !c->data || !c->xh || !(c->sids & 2u)) {
			tfinal("TBV TDART E2E FAIL stage=state (op 1 and tb pcidev 2 first) phase=%u data=%d xh=%d sids=0x%x", td_d.phase, c->data != NULL, c->xh != 0, c->sids);
			return;
		}
		if (td_ctx_build(port, addr)) {
			tfinal("TBV TDART E2E FAIL stage=ctx");
			return;
		}
		td_refused = td_ok = 0;
		dm_bitmap(c->dart, NULL, 1);
		is0 = t_read32(NULL, pc + 0x100);
		td_p0w(pc, DM_RID2SID + 4, DM_XRID | 1u << 16 | 0x80000000u);
		td_p0w(pc, DM_MSIADDR, td_ctx.msi_lo);
		td_p0w(pc, DM_MSIADDRH, td_ctx.msi_hi);
		for (k = td_ctx.pool_base; k < td_ctx.pool_base + td_ctx.pool_count; k++)
			td_p0w(pc, DM_TABLE + 4 * k, 0x80000000u | k);
		td_p0w(pc, DM_MSICFG, 1);
		tw("TBMON tdart: e2e port regs 0x168=%08x 0x16c=%08x 0x124=%08x table[%u]=%08x r2s[1]=%08x ok=%u refused=%u", (unsigned)t_read32(NULL, pc + DM_MSIADDR),
		   (unsigned)t_read32(NULL, pc + DM_MSIADDRH), (unsigned)t_read32(NULL, pc + DM_MSICFG), d, (unsigned)t_read32(NULL, pc + DM_TABLE + 4 * d),
		   (unsigned)t_read32(NULL, pc + DM_RID2SID + 4), td_ok, td_refused);
		dm_xmsi(xc, 1, addr, d);
		rc = dm_xrun(c, (uint64_t)c->data, 1, vec, &rr); /* structures at their physical address: IOVA = PA through the identity table */
		is1 = t_read32(NULL, pc + 0x100);
		first = dm_bitmap(c->dart, detail, 1);
		dm_xmsi(xc, 0, 0, 0);
		for (k = td_ctx.pool_base; k < td_ctx.pool_base + td_ctx.pool_count; k++)
			td_p0w(pc, DM_TABLE + 4 * k, 0);
		td_p0w(pc, DM_MSICFG, 0);
		if (is1 & ~is0 & 0x80000u)
			w32(pc + 0x100, 0x80000u);
		(void)dm_hw(vec, &hw);
		tfinal("TBV TDART E2E %s seen=%d(pre=%u) noop_cc=%d ev=%u usbsts=%08x iman=%08x intstat %08x->%08x bitmap_first=%d p0_ok=%u p0_refused=%u fault=0x%lx",
		       !rc && !T.fault && rr.seen == 1 && rr.cc == 1 && !td_refused && first < 0 ? "PASS" : "FAIL", rr.seen, (rr.hw0 >> (vec & 31)) & 1, rr.cc, rr.ev, (unsigned)rr.sts,
		       (unsigned)rr.iman, (unsigned)is0, (unsigned)is1, first, td_ok, td_refused, (unsigned long)T.fault);
		break;
	}
	case 6: {
		struct pdctx *c = &PD[port - 2];
		uint64_t pc = c->pc, ecam = pc_ecam[port - 2], xc = ecam_at(ecam, 4, 0, 0);
		const unsigned d = 168;
		uint64_t addr = DM_WLAN_F;
		struct dmr rr;
		uint32_t detail[8] = {0}, is0, is1, hw = 0;
		unsigned vec = 0x720u + d, k;
		unsigned long n_on, n_msi, n_clr;
		int s_on, s_msi, s_clr = -99, first, rc;

		if (td_d.phase != TBDART_UP || !c->data || !c->xh || !(c->sids & 2u)) {
			tfinal("TBV TDART RC FAIL stage=state (op 1 and tb pcidev 2 first) phase=%u data=%d xh=%d sids=0x%x", td_d.phase, c->data != NULL, c->xh != 0, c->sids);
			return;
		}
		if (td_rc_setup(port) || td_ctx_build(port, addr)) {
			tfinal("TBV TDART RC FAIL stage=setup");
			return;
		}
		td_svc.state[2] |= TBSVC_PRE_CIO_PS; /* the monitor brought ACIO up itself (tb h4a) */
		td_refused = td_ok = 0;
		dm_bitmap(c->dart, NULL, 1);
		is0 = t_read32(NULL, pc + 0x100);
		s_on = td_rc_call(TBRC_OP_PCIE, 1, &n_on);
		s_msi = td_rc_call(TBRC_OP_MSI, 1, &n_msi);
		tw("TBMON tdart: rc PCIE on st=%d (%lu ns) MSI on st=%d (%lu ns) i2a+0x80=%08x 0x168=%08x 0x16c=%08x 0x124=%08x table[%u]=%08x rc accesses=%u call_max=%u gate_on=%d", s_on, n_on, s_msi, n_msi,
		   (unsigned)t_read32(NULL, td_rc.cfg.i2a + 0x80), (unsigned)t_read32(NULL, pc + DM_MSIADDR), (unsigned)t_read32(NULL, pc + DM_MSIADDRH), (unsigned)t_read32(NULL, pc + DM_MSICFG), d,
		   (unsigned)t_read32(NULL, pc + DM_TABLE + 4 * d), td_rc.accesses, td_rc.call_max, td_rc.gate_on);
		/* the guest's own writes through the allowlist: RID2SID and the same MSI words (accepted when equal) */
		td_p0w(pc, DM_RID2SID + 4, DM_XRID | 1u << 16 | 0x80000000u);
		td_p0w(pc, DM_MSIADDR, td_ctx.msi_lo);
		td_p0w(pc, DM_MSIADDRH, td_ctx.msi_hi);
		td_p0w(pc, DM_MSICFG, 1);
		if (s_msi == TBSVC_OK) {
			dm_xmsi(xc, 1, addr, d);
			rc = dm_xrun(c, (uint64_t)c->data, 1, vec, &rr);
			is1 = t_read32(NULL, pc + 0x100);
			first = dm_bitmap(c->dart, detail, 1);
			dm_xmsi(xc, 0, 0, 0);
			if (is1 & ~is0 & 0x80000u)
				w32(pc + 0x100, 0x80000u);
			(void)dm_hw(vec, &hw);
		} else {
			memset(&rr, 0, sizeof rr);
			rr.cc = -1;
			rc = -9;
			first = -2;
			is1 = is0;
		}
		s_clr = td_rc_call(TBRC_OP_MSI, 0, &n_clr);
		(void)k;
		tfinal("TBV TDART RC %s on=%d msi=%d clr=%d seen=%d(pre=%u) noop_cc=%d ev=%u intstat %08x->%08x bitmap_first=%d p0_ok=%u p0_refused=%u after_clr 0x124=%08x table[%u]=%08x fault=0x%lx",
		       !rc && !T.fault && s_on == TBSVC_OK && s_msi == TBSVC_OK && s_clr == TBSVC_OK && rr.seen == 1 && rr.cc == 1 && !td_refused && first < 0 ? "PASS" : "FAIL", s_on, s_msi, s_clr, rr.seen,
		       (rr.hw0 >> (vec & 31)) & 1, rr.cc, rr.ev, (unsigned)is0, (unsigned)is1, first, td_ok, td_refused, (unsigned)t_read32(NULL, pc + DM_MSICFG), d,
		       (unsigned)t_read32(NULL, pc + DM_TABLE + 4 * d), (unsigned long)T.fault);
		break;
	}
	case 5: {
		struct { uint32_t off, v; const char *what; } bad[] = {
			{DM_RID2SID + 4, DM_XRID | 0u << 16 | 0x80000000u, "rid2sid -> sid 0"},
			{DM_RID2SID + 4, DM_XRID | 253u << 16 | 0x80000000u, "rid2sid -> 253"},
			{DM_RID2SID + 4, DM_XRID | 255u << 16 | 0x80000000u, "rid2sid -> 255"},
			{DM_RID2SID + 4, DM_XRID | 3u << 16 | 0x80000000u, "rid2sid -> sid 3 (not bound)"},
			{DM_MSIADDR, 0xfffff000u, "msiaddr other"},
			{DM_TABLE + 4 * 0x80, 0x80000080u, "table index outside the pool"},
			{DM_TABLE + 4 * 0xa0, 0x80000100u, "table value outside the pool"},
			{DM_MSICFG, 2, "msicfg 2"},
			{0x8c, 0x11, "pme turn-off"},
		};
		unsigned i, n = 0;

		if (td_ctx_build(port, DM_WLAN_F)) {
			tfinal("TBV TDART PROBE FAIL stage=ctx");
			return;
		}
		for (i = 0; i < sizeof bad / sizeof bad[0]; i++) {
			int rc = tbp0_check(&td_ctx, bad[i].off, 4, 1, t_read32(NULL, pc_base[port - 2] + bad[i].off), bad[i].v);

			tw("TBMON tdart: probe %s -> rc=%d", bad[i].what, rc);
			n += rc != 0;
		}
		tfinal("TBV TDART PROBE %s refused=%u/%u", n == sizeof bad / sizeof bad[0] ? "PASS" : "FAIL", n, (unsigned)(sizeof bad / sizeof bad[0]));
		break;
	}
	default:
		tfinal("TBV TDART FAIL stage=op (1 install, 2 remove, 3 status, 4 e2e, 5 probes)");
	}
}

/* ---- tb p0chk <port 2> <0|1>: while on, every write the monitor makes into the root port's page 0 (the F4 sequence of `tb pcie`, its tunables,
 * `tb off`) is first judged by tbp0_check, the same pure rule the EL2 trap applies; a refused write is skipped and counted. The accepted and the refused
 * counts are printed at the end of `tb pcie` / `tb off` through `tb p0chk 2 2` (status). ---- */
static int p0_on;
static uint64_t p0_base;
static struct tbp0_ctx p0_ctx;
static unsigned p0_ok_n, p0_ref_n;

static int p0chk_hit(uint64_t a, uint32_t v)
{
	uint32_t old;
	int rc;

	if (!p0_on || a < p0_base || a >= p0_base + TBP0_PAGE_SIZE)
		return 0;
	if (tbmon_glue_rd32(a, &old))
		return 0; /* the accessor reports the fault itself */
	rc = tbp0_check(&p0_ctx, (uint32_t)(a - p0_base), 4, 1, old, v);
	if (rc) {
		p0_ref_n++;
		tw("TBMON p0chk: write 0x%x=0x%08x REFUSED rc=%d (old 0x%08x)", (unsigned)(a - p0_base), (unsigned)v, rc, (unsigned)old);
		return 1;
	}
	p0_ok_n++;
	return 0;
}

static void cmd_p0chk(unsigned port)
{
	char path[24];
	int pathv[8], node;
	u32 len = 0;
	const uint32_t *p;
	unsigned i;
	uint64_t pc = 0;

	if (!port_ok(port, "P0CHK"))
		return;
	reset_run();
	if (port != 2) {
		tfinal("TBV P0CHK FAIL stage=port (2 only)");
		return;
	}
	if (arg_mask == 2) {
		tfinal("TBV P0CHK STATUS on=%d ok=%u refused=%u", p0_on, p0_ok_n, p0_ref_n);
		return;
	}
	if (!arg_mask) {
		p0_on = 0;
		tfinal("TBV P0CHK OFF ok=%u refused=%u", p0_ok_n, p0_ref_n);
		return;
	}
	snprintf(path, sizeof path, "/arm-io/apciec%u", port - 1);
	node = adt_path_offset_trace(adt, path, pathv);
	if (node < 0 || adt_get_reg(adt, pathv, "reg", 2, &pc, NULL)) {
		tfinal("TBV P0CHK FAIL stage=adt");
		return;
	}
	memset(&p0_ctx, 0, sizeof p0_ctx);
	p = adt_getprop(adt, node, "apcie-config-tunables", &len);
	for (i = 0; p && i + 6 <= len / 4 && p0_ctx.ntun < TBP0_MAX_TUN; i += 6) {
		p0_ctx.tun[p0_ctx.ntun].off = p[i];
		p0_ctx.tun[p0_ctx.ntun].mask = p[i + 2];
		p0_ctx.tun[p0_ctx.ntun].value = p[i + 4];
		p0_ctx.ntun++;
	}
	p0_ctx.owned_sid[0] = TBP_SOC_OWNED_SIDS & ~1u;
	p0_ctx.s_i2a = TBP_SOC_S_I2A;
	p0_ctx.pool_base = 0xa0;
	p0_ctx.pool_count = 0x20;
	p0_ctx.msi_lo = (uint32_t)DM_WLAN_F & 0xfffffff0u;
	p0_ctx.msi_hi = (uint32_t)(DM_WLAN_F >> 32) & 0x3ffu;
	if (tbp0_ctx_check(&p0_ctx)) {
		tfinal("TBV P0CHK FAIL stage=ctx");
		return;
	}
	p0_base = pc;
	p0_ok_n = p0_ref_n = 0;
	p0_on = 1;
	tfinal("TBV P0CHK ON page0=0x%lx tunables=%u", (unsigned long)pc, p0_ctx.ntun);
}
