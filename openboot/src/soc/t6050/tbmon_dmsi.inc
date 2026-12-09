/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* tbmon_dmsi.inc: `tb dmsi <port> <exp>` (TB_MON_WRITE=1 builds), included by tbmon_w.c after cmd_dnic. Hardware-facing diagnostic for the P2c plan
 * (private plan, section 5.12 gates M2a, M2b, M3): where the dock xHCI's MSI goes on the port's INTR2AXI path, which DART stream carries it, whether a
 * stream with TCR 1 and no table contains DMA, and what the DART accepts. Run after `tb pcie <port>; tb pcidev <port>`. Volatile writes only: the
 * port-config MSI registers (MSICFG 0x124, MSIADDR 0x168 / 0x16c, table 0x3800 + 4 d, RID2SID 0x828 + 4 i), dart-apciec<n> TCR / TTBR / enable /
 * flush / exception bitmap, the xHCI's own registers and the xHCI MSI capability. Every experiment puts back what it changed; `tb off` closes the rest.
 * No interrupt is taken: the MSI is observed as the level of the AIC input (HW_STATE word, before routing and masking, as usbpt_probe.c reads it).
 *
 * exp 1  M2a: MSIADDR 0xFFFFF000 (ADT msi-address), data 160, every stream but the xHCI's closed. Reads the DART exception bitmap (0x4000..0x401c) and
 *        the detail of the first stream set (0x8000 + 0x40 * SID): that stream is the INTR2AXI stream S, the detail names the address it wrote.
 * exp 2  M2b form B: as 1 with data 161 and TCR[S] = 0 (untranslated).
 * exp 3  M2b form A: as 1 with data 162 and TCR[S] = translate with a one-page table of the doorbell page (from exp 1, else the AIC base).
 * exp 4  form B, MSIADDR 0xFFFFF040, data 163.
 * exp 5  form B, MSIADDR = the wlan MSI frame's SETSPI (0x1F001500040), data 164.   exp 6  form A, same address, data 165.
 * exp 7  form B, 0xFFFFF000, data 192 (pool of apciec2).   exp 8  data 223.   exp 9  form B, data 191 (last of apciec1's pool).
 * exp 10 M3 (1): the xHCI's RID2SID entry removed, SID 0 carries the table: a No-Op with DMA.
 * exp 11..16 M3 (2): the xHCI's RID -> SID 253 (11, 12, 13) or 255 (14, 15, 16): 11/14 TCR 1 no table, structures at the usual IOVA; 12/15 TCR 1 no table,
 *        structures at their physical address (IOVA = PA); 13/16 TCR 0 and the stream-enable bit clear, structures at their physical address.
 * exp 17..26 M3 (3): the data area mapped for SID 1 at IOVA 0x4000, 0x80000000, 0xFFFC0000, 0x100000000, 0x10000000000, 0x1FFFFFC0000, 0x3FFFFFC0000,
 *        0x7FFFFFC0000, 0xFFFFFFC0000 and 0x280180000 (the doorbell page of exp 1 lies inside it: tells whether that IOVA range is translatable).
 * exp 27 M3 (4)(5): time of 64 register reads and writes of the DART and of one flush by SID.
 * exp 28 form A (0xFFFFF000, data 166) and 29 (wlan frame address, data 167) with the INTR2AXI stream's enable bit set; 30 form B with it set (data 168).
 */
#include "../../aic.h"

#define DM_MSIADDR 0x168u
#define DM_MSIADDRH 0x16cu
#define DM_MSICFG 0x124u
#define DM_TABLE 0x3800u
#define DM_RID2SID 0x828u
#define DM_BM 0x4000u
#define DM_DET 0x8000u
#define DM_XRID 0x0400u
#define DM_WLAN_F 0x1F001500040ULL /* the wlan MSI frame (EcamBase 0x1F001400000 + 1 MiB) + SETSPI_NS 0x40: console log "wlan: ecam 0x1F001400000" */

static unsigned dm_val = ~0u; /* exp 31..34: the table value (AIC index) differs from the device's data */
static int dm_S = -1;    /* the INTR2AXI stream found by exp 1 */
static uint64_t dm_db;   /* the doorbell address read from its fault detail, 0 = not parsed */
static void *dm_t[3];

/* AIC input level of vector vec (HW_STATE); -1 when there is no AIC */
static int dm_hw(unsigned vec, uint32_t *w)
{
	uint64_t a;

	if (!aic || !aic->max_irq)
		return -1;
	a = aic->base + aic->regs.mask_clr + (uint64_t)(aic->max_irq >> 5) * 4 + (uint64_t)(vec / aic->max_irq) * aic->intmaskclear_stride + (uint64_t)((vec % aic->max_irq) >> 5) * 4;
	*w = t_read32(NULL, a);
	return (int)((*w >> (vec & 31)) & 1);
}

static int dm_flush(uint64_t dart, unsigned sid, unsigned long *us)
{
	u64 t0 = get_ticks();
	int r;

	w32(dart + D_TLB, 0x100u | sid);
	r = pq_poll(dart + D_TLB, 0x80000000u, 0, 500000, NULL, NULL);
	if (us)
		*us = us_since(t0);
	return r;
}

/* a three-level table for 16 pages at iova -> m (or, with leaf_pa, one page at iova -> leaf_pa); in dm_t */
static int dm_build(uint64_t iova, uint64_t m, unsigned npages, uint64_t leaf_pa)
{
	unsigned i;

	for (i = 0; i < 3; i++) {
		dm_t[i] = memalign(H5_SZ, H5_SZ);
		if (!dm_t[i])
			return -1;
		memset(dm_t[i], 0, H5_SZ);
	}
	if (((iova >> 14) & 0x7ff) + npages > 0x800)
		return -2;
	((uint64_t *)dm_t[0])[(iova >> 36) & 0x7ff] = d_tbl((uint64_t)dm_t[1]);
	((uint64_t *)dm_t[1])[(iova >> 25) & 0x7ff] = d_tbl((uint64_t)dm_t[2]);
	for (i = 0; i < npages; i++)
		((uint64_t *)dm_t[2])[((iova >> 14) & 0x7ff) + i] = d_leaf(leaf_pa ? leaf_pa : m + (uint64_t)i * H5_SZ);
	for (i = 0; i < 3; i++)
		dc_civac_range(dm_t[i], H5_SZ);
	return 0;
}

static void dm_free(void)
{
	unsigned i;

	for (i = 0; i < 3; i++) {
		free(dm_t[i]);
		dm_t[i] = NULL;
	}
}

static uint32_t dm_ttbr(const void *l0) { return (uint32_t)((((uint64_t)l0 >> 14) << 2) | 1); }

/* the xHCI's MSI capability: address, data, enable (on) or disable */
static void dm_xmsi(uint64_t xc, int on, uint64_t addr, unsigned data)
{
	unsigned msi, msix;
	uint32_t c, cx, ctl;

	pd_caps(xc, &msi, &c, &msix, &cx);
	if (!msi)
		return;
	ctl = c & 0xffffu;
	if (!on) {
		w32(xc + msi, (t_read32(NULL, xc + msi) & 0xffffu) | ((ctl & ~1u) << 16));
		return;
	}
	w32(xc + msi + 4, (uint32_t)addr);
	if (ctl & 0x80u) {
		w32(xc + msi + 8, (uint32_t)(addr >> 32));
		w32(xc + msi + 12, data);
	} else
		w32(xc + msi + 8, data);
	w32(xc + msi, (t_read32(NULL, xc + msi) & 0xffffu) | (((ctl & ~0x70u) | 1u) << 16));
}

struct dmr {
	int cc, seen;
	unsigned ev;
	uint32_t sts, iman, hw0, hw1;
	unsigned long t_noop, t_seen;
};

/* one xHCI bring-up with its structures at IOVA b, a No-Op command, and (ie) interrupter 0 enabled so the first event posts an MSI; vec = the AIC input to
 * watch (0 = none). 0 or a negative stage. */
static int dm_xrun(struct pdctx *c, uint64_t b, int ie, unsigned vec, struct dmr *r)
{
	uint64_t xh = c->xh, op, ir, db;
	uint8_t *m = c->data;
	uint32_t cap0, hcs1, hcs2, dboff, rts, ps, v = 0, sts = 0, w;
	unsigned cl, nsp, k, pg;
	struct dxev e;
	u64 t0;
	int rc;

	memset(r, 0, sizeof *r);
	r->cc = -1;
	cap0 = t_read32(NULL, xh);
	hcs1 = t_read32(NULL, xh + 4);
	hcs2 = t_read32(NULL, xh + 8);
	dboff = t_read32(NULL, xh + 0x14) & ~3u;
	rts = t_read32(NULL, xh + 0x18) & ~0x1fu;
	cl = cap0 & 0xffu;
	nsp = ((hcs2 >> 27) & 0x1fu) | ((hcs2 >> 21) & 0x1fu) << 5;
	op = xh + cl;
	ir = xh + rts + 0x20;
	db = xh + dboff;
	(void)hcs1;
	if (T.fault || cl < 0x20 || !dboff || !rts)
		return -1;
	ps = t_read32(NULL, op + 8) & 0xffffu;
	pg = ps ? 4096u << __builtin_ctz(ps) : 0;
	if (!pg || DX_SPB + (uint64_t)nsp * pg > PD_DMA_SZ)
		return -2;
	c->xrun = 1;
	if (t_read32(NULL, op) & 1u) {
		w32(op, t_read32(NULL, op) & ~1u);
		if (pq_poll(op + 4, 1, 1, 50000, &v, NULL))
			return -3;
	}
	w32(op, 2u);
	rc = pq_poll(op, 2u, 0, 1000000, &v, NULL);
	if (!rc)
		rc = pq_poll(op + 4, 0x800u, 0, 1000000, &sts, NULL);
	if (rc || T.fault)
		return -4;
	memset(m, 0, PD_DMA_SZ);
	((uint64_t *)(m + DX_DCBAA))[0] = nsp ? b + DX_SPA : 0;
	for (k = 0; k < nsp; k++)
		((uint64_t *)(m + DX_SPA))[k] = b + DX_SPB + (uint64_t)k * pg;
	((uint64_t *)(m + DX_ERST))[0] = b + DX_EVT;
	((uint32_t *)(m + DX_ERST))[2] = DX_NEVT;
	((uint32_t *)(m + DX_CMD))[3] = 23u << 10 | 1u;
	dc_civac_range(m, PD_DMA_SZ);
	sysop("dsb sy");
	w32(op + 0x38, DX_SLOTS);
	w64(op + 0x30, b + DX_DCBAA);
	w64(op + 0x18, (b + DX_CMD) | 1u);
	w32(ir, ie ? 3u : 1u); /* IMAN: IP cleared, IE */
	w32(ir + 8, 1u);
	w64(ir + 0x18, b + DX_EVT);
	w64(ir + 0x10, b + DX_ERST);
	if (vec)
		dm_hw(vec, &r->hw0);
	w32(op, ie ? 5u : 1u); /* RS, INTE */
	rc = pq_poll(op + 4, 1u, 0, 100000, &sts, NULL);
	if (rc || T.fault)
		return -5;
	memset(&e, 0, sizeof e);
	e.ring = (uint32_t *)(m + DX_EVT);
	e.iova = b + DX_EVT;
	e.ccs = 1;
	t0 = get_ticks();
	w32(db, 0);
	for (;;) {
		r->cc = dx_drain(&e, ir, b + DX_CMD);
		if (r->cc >= 0 || T.fault || us_since(t0) > 100000)
			break;
	}
	r->t_noop = us_since(t0);
	r->ev = e.n;
	if (vec && ie) { /* the level of the AIC input: up to 20 ms after the controller started */
		for (;;) {
			rc = dm_hw(vec, &w);
			r->hw1 = w;
			if (rc == 1 || T.fault || us_since(t0) > 20000)
				break;
		}
		r->seen = rc;
		r->t_seen = us_since(t0);
	}
	r->sts = t_read32(NULL, op + 4);
	r->iman = t_read32(NULL, ir);
	return 0;
}

/* the DART exception bitmap: prints the words that are set and, for the first stream, the 8 detail words; first = that stream or -1 */
static int dm_bitmap(uint64_t dart, uint32_t *detail, int clear)
{
	unsigned i, b;
	int first = -1;
	char ln[160];
	unsigned nl = 0;

	for (i = 0; i < 8; i++) {
		uint32_t w = t_read32(NULL, dart + DM_BM + 4 * i);

		if (!w)
			continue;
		if (nl + 24 < sizeof ln)
			nl += (unsigned)snprintf(ln + nl, sizeof ln - nl, " [%u]=%08x", i, (unsigned)w);
		for (b = 0; b < 32; b++)
			if ((w & (1u << b)) && first < 0)
				first = (int)(32 * i + b);
		if (clear)
			w32(dart + DM_BM + 4 * i, w);
	}
	if (first >= 0 && detail)
		for (i = 0; i < 8; i++)
			detail[i] = t_read32(NULL, dart + DM_DET + 0x40 * (unsigned)first + 4 * i);
	tw("TBMON dmsi: bitmap%s first=%d err=%08x", nl ? ln : " none", first, (unsigned)t_read32(NULL, dart + D_ERR));
	return first;
}

static void dm_msi_exp(struct pdctx *c, unsigned port, unsigned ex, uint64_t addr, unsigned d, int fm)
{
	int form = fm & 3, enb = (fm & 4) != 0; /* fm bit 2: set the INTR2AXI stream's enable bit too (exp 28..30) */
	uint32_t ens0 = 0;
	uint64_t pc = c->pc, ecam = pc_ecam[port - 2], xc = ecam_at(ecam, 4, 0, 0);
	uint32_t detail[8] = {0}, is0, is1, tcr0 = 0, ttbr0 = 0, hw = 0;
	struct dmr r;
	unsigned long tf = 0;
	int first, rc, usedS = -1;
	uint64_t dbp = dm_db ? dm_db : (aic ? aic->base : 0);
	unsigned val = dm_val == ~0u ? d : dm_val;
	unsigned vec = 0x720u + val;

	if (form && dm_S < 0) {
		tfinal("TBV DMSI FAIL exp=%u stage=state (run exp 1 first: the INTR2AXI stream is not known)", ex);
		return;
	}
	dm_bitmap(c->dart, NULL, 1); /* clear what is there */
	is0 = t_read32(NULL, pc + 0x100);
	w32(pc + DM_MSIADDR, (uint32_t)addr & 0xfffffff0u);
	w32(pc + DM_MSIADDRH, (uint32_t)(addr >> 32) & 0x3ffu);
	w32(pc + DM_TABLE + 4 * d, 0x80000000u | (val & 0x1ffu));
	w32(pc + DM_MSICFG, 1);
	tw("TBMON dmsi: exp=%u port regs 0x168=%08x 0x16c=%08x 0x124=%08x table[%u]=%08x aic base=0x%lx max_irq=%u", ex, (unsigned)t_read32(NULL, pc + DM_MSIADDR),
	   (unsigned)t_read32(NULL, pc + DM_MSIADDRH), (unsigned)t_read32(NULL, pc + DM_MSICFG), d, (unsigned)t_read32(NULL, pc + DM_TABLE + 4 * d), aic ? (unsigned long)aic->base : 0ul,
	   aic ? (unsigned)aic->max_irq : 0u);
	dm_xmsi(xc, 1, addr, d);
	if (form == 2 && !dbp) {
		tfinal("TBV DMSI FAIL exp=%u stage=state (no doorbell address: no AIC and exp 1 found none)", ex);
		return;
	}
	if (form) {
		usedS = dm_S;
		if (enb) {
			ens0 = t_read32(NULL, c->dart + D_ENS + 4 * ((unsigned)dm_S / 32));
			w32(c->dart + D_ENS + 4 * ((unsigned)dm_S / 32), 1u << ((unsigned)dm_S % 32));
		}
		tcr0 = t_read32(NULL, c->dart + D_TCR + 4 * (unsigned)dm_S);
		ttbr0 = t_read32(NULL, c->dart + D_TTBR + 4 * (unsigned)dm_S);
		if (form == 1) { /* B: untranslated */
			w32(c->dart + D_TCR + 4 * (unsigned)dm_S, 0);
		} else { /* A: a table with the doorbell page */
			if (dm_build(dbp & ~(uint64_t)(H5_SZ - 1), 0, 1, dbp & ~(uint64_t)(H5_SZ - 1))) {
				tfinal("TBV DMSI FAIL exp=%u stage=table", ex);
				dm_free();
				return;
			}
			w32(c->dart + D_TTBR + 4 * (unsigned)dm_S, dm_ttbr(dm_t[0]));
			w32(c->dart + D_TCR + 4 * (unsigned)dm_S, D_TCR_ON);
		}
		dm_flush(c->dart, (unsigned)dm_S, &tf);
		tw("TBMON dmsi: S=%d tcr %08x -> %08x ttbr %08x -> %08x flush %luus", dm_S, (unsigned)tcr0, (unsigned)t_read32(NULL, c->dart + D_TCR + 4 * (unsigned)dm_S), (unsigned)ttbr0,
		   (unsigned)t_read32(NULL, c->dart + D_TTBR + 4 * (unsigned)dm_S), tf);
	}
	rc = dm_xrun(c, c->iova, 1, vec, &r);
	is1 = t_read32(NULL, pc + 0x100);
	first = dm_bitmap(c->dart, detail, 1);
	if (first >= 0 && !form) {
		uint64_t a = (uint64_t)detail[2] | (uint64_t)detail[3] << 32;

		dm_S = first;
		if (a && (a >> 40) == 0)
			dm_db = a;
	}
	if (first >= 0)
		tw("TBMON dmsi: detail S=%d %08x %08x %08x %08x %08x %08x %08x %08x", first, (unsigned)detail[0], (unsigned)detail[1], (unsigned)detail[2], (unsigned)detail[3],
		   (unsigned)detail[4], (unsigned)detail[5], (unsigned)detail[6], (unsigned)detail[7]);
	/* put everything back */
	dm_xmsi(xc, 0, 0, 0);
	w32(pc + DM_TABLE + 4 * d, 0);
	w32(pc + DM_MSICFG, 0);
	if (is1 & ~is0 & 0x80000u)
		w32(pc + 0x100, 0x80000u); /* the MSI_BAD_DATA cause: write one to clear */
	if (form) {
		w32(c->dart + D_TCR + 4 * (unsigned)dm_S, 1);
		w32(c->dart + D_TTBR + 4 * (unsigned)dm_S, 0);
		if (enb && !(ens0 & (1u << ((unsigned)dm_S % 32))))
			w32(c->dart + D_DIS + 4 * ((unsigned)dm_S / 32), 1u << ((unsigned)dm_S % 32));
		dm_flush(c->dart, (unsigned)dm_S, NULL);
		dm_free();
	}
	(void)dm_hw(vec, &hw);
	tfinal("TBV DMSI %s exp=%u form=%c addr=0x%lx data=%u vec=%u S=%d seen=%d(pre=%u) %luus noop_cc=%d ev=%u usbsts=%08x iman=%08x intstat %08x->%08x bitmap_first=%d db=0x%lx fault=0x%lx",
	       !rc && !T.fault ? "OK" : "FAIL", ex, form == 0 ? '-' : form == 1 ? 'B' : 'A', (unsigned long)addr, d, vec, first >= 0 && !form ? first : usedS, r.seen, (r.hw0 >> (vec & 31)) & 1,
	       r.t_seen, r.cc, r.ev, (unsigned)r.sts, (unsigned)r.iman, (unsigned)is0, (unsigned)is1, first, (unsigned long)dm_db, (unsigned long)T.fault);
	if (rc)
		tw("TBMON dmsi: dm_xrun stage %d", rc);
}

/* M3 (1), (2), (3): a No-Op with DMA under a stream and table setup. sid / ridsid: the stream the xHCI's RID is mapped to (0 = remove the entry);
 * tcr: the stream's TCR (-1 = leave); enbit: set the stream-enable bit; b: the IOVA of the structures; own: install a table for b on the stream */
static void dm_dma_exp(struct pdctx *c, unsigned ex, int ridsid, int sid, int tcr, int enbit, uint64_t b, int own)
{
	uint64_t pc = c->pc;
	uint32_t r2s = t_read32(NULL, pc + DM_RID2SID + 4), s_tcr = 0, s_ttbr = 0, ens = 0, ens0;
	struct dmr r;
	unsigned long tf = 0;
	int rc, first;
	uint32_t detail[8] = {0};
	unsigned s = (unsigned)sid;

	dm_bitmap(c->dart, NULL, 1);
	s_tcr = t_read32(NULL, c->dart + D_TCR + 4 * s);
	s_ttbr = t_read32(NULL, c->dart + D_TTBR + 4 * s);
	ens0 = t_read32(NULL, c->dart + D_ENS + 4 * (s / 32));
	if (own) {
		if (dm_build(b, (uint64_t)c->data, PD_DMA_SZ / H5_SZ, 0)) {
			tfinal("TBV DMSI FAIL exp=%u stage=table", ex);
			dm_free();
			return;
		}
		w32(c->dart + D_TTBR + 4 * s, dm_ttbr(dm_t[0]));
	}
	if (tcr >= 0)
		w32(c->dart + D_TCR + 4 * s, (uint32_t)tcr);
	if (enbit)
		w32(c->dart + D_ENS + 4 * (s / 32), 1u << (s % 32));
	else
		w32(c->dart + D_DIS + 4 * (s / 32), 1u << (s % 32));
	dm_flush(c->dart, s, &tf);
	ens = t_read32(NULL, c->dart + D_ENS + 4 * (s / 32));
	if (ridsid >= 0)
		w32(pc + DM_RID2SID + 4, ridsid ? (DM_XRID | (uint32_t)ridsid << 16 | 0x80000000u) : 0);
	tw("TBMON dmsi: exp=%u rid2sid[1]=%08x -> %08x sid=%u tcr %08x -> %08x ttbr %08x -> %08x enable %08x -> %08x flush %luus b=0x%lx", ex, (unsigned)r2s,
	   (unsigned)t_read32(NULL, pc + DM_RID2SID + 4), s, (unsigned)s_tcr, (unsigned)t_read32(NULL, c->dart + D_TCR + 4 * s), (unsigned)s_ttbr,
	   (unsigned)t_read32(NULL, c->dart + D_TTBR + 4 * s), (unsigned)ens0, (unsigned)ens, tf, (unsigned long)b);
	rc = dm_xrun(c, b, 0, 0, &r);
	first = dm_bitmap(c->dart, detail, 1);
	if (first >= 0)
		tw("TBMON dmsi: detail S=%d %08x %08x %08x %08x %08x %08x %08x %08x", first, (unsigned)detail[0], (unsigned)detail[1], (unsigned)detail[2], (unsigned)detail[3],
		   (unsigned)detail[4], (unsigned)detail[5], (unsigned)detail[6], (unsigned)detail[7]);
	/* restore: the xHCI is stopped first so no DMA is in flight while the streams change */
	if (c->xh) {
		uint64_t op = c->xh + (t_read32(NULL, c->xh) & 0xffu);

		w32(op, 0);
		pq_poll(op + 4, 1, 1, 50000, NULL, NULL);
	}
	w32(pc + DM_RID2SID + 4, r2s);
	if (own || tcr >= 0) {
		w32(c->dart + D_TCR + 4 * s, s_tcr);
		w32(c->dart + D_TTBR + 4 * s, s_ttbr);
		if (enbit && !(ens0 & (1u << (s % 32))))
			w32(c->dart + D_DIS + 4 * (s / 32), 1u << (s % 32));
		else if (!enbit && (ens0 & (1u << (s % 32))))
			w32(c->dart + D_ENS + 4 * (s / 32), 1u << (s % 32));
		dm_flush(c->dart, s, NULL);
	}
	dm_free();
	tfinal("TBV DMSI %s exp=%u rid_sid=%d sid=%u tcr=%d en=%d b=0x%lx noop_cc=%d ev=%u %luus usbsts=%08x bitmap_first=%d dart_err=%08x fault=0x%lx", !rc && !T.fault ? "OK" : "FAIL", ex,
	       ridsid, s, tcr, enbit, (unsigned long)b, r.cc, r.ev, r.t_noop, (unsigned)r.sts, first, (unsigned)t_read32(NULL, c->dart + D_ERR), (unsigned long)T.fault);
	if (rc)
		tw("TBMON dmsi: dm_xrun stage %d", rc);
}

/* M3 (4)(5): the cost of a DART register access and of one flush by SID */
static void dm_cost(struct pdctx *c)
{
	u64 t0;
	unsigned i;
	unsigned long rd_ns, wr_ns, fl_us = 0, fl2_us = 0, fl3_us = 0;
	uint32_t v = 0, p0, p1, p2, p3;

	p0 = t_read32(NULL, c->dart);
	p1 = t_read32(NULL, c->dart + 4);
	p2 = t_read32(NULL, c->dart + 8);
	p3 = t_read32(NULL, c->dart + 12);
	t0 = get_ticks();
	for (i = 0; i < 64; i++)
		v = t_read32(NULL, c->dart + D_TCR + 4 * 100);
	rd_ns = t_ns(get_ticks() - t0) / 64;
	t0 = get_ticks();
	for (i = 0; i < 64; i++)
		w32(c->dart + D_TTBR + 4 * 100, 0);
	wr_ns = t_ns(get_ticks() - t0) / 64;
	dm_flush(c->dart, 1, &fl_us);
	dm_flush(c->dart, 100, &fl2_us);
	dm_flush(c->dart, 100, &fl3_us);
	tfinal("TBV DMSI OK exp=27 params %08x %08x %08x %08x tcr[100]=%08x read=%luns write=%luns flush sid1=%luus sid100=%luus again=%luus fault=0x%lx", (unsigned)p0, (unsigned)p1, (unsigned)p2, (unsigned)p3, (unsigned)v, rd_ns, wr_ns, fl_us, fl2_us,
	       fl3_us, (unsigned long)T.fault);
}

static void cmd_dmsi(unsigned port)
{
	struct pdctx *c = &PD[port - 2];
	static const uint64_t iovas[] = {0x4000ULL, 0x80000000ULL, 0xFFFC0000ULL, 0x100000000ULL, 0x10000000000ULL, 0x1FFFFFC0000ULL, 0x3FFFFFC0000ULL, 0x7FFFFFC0000ULL, 0xFFFFFFC0000ULL, 0x280180000ULL};
	unsigned ex = (arg_mask >> 4) * 10 + (arg_mask & 15); /* the digits typed are decimal: tb dmsi 2 24 is experiment 24 */

	if (!port_ok(port, "DMSI"))
		return;
	reset_run();
	set_step("dmsi");
	if (!c->xh || !c->data || !(c->sids & 2u) || !pc_base[port - 2]) {
		tfinal("TBV DMSI FAIL exp=%u stage=state (run tb pcie %u and tb pcidev %u first)", ex, port, port);
		return;
	}
	switch (ex) {
	case 1: dm_msi_exp(c, port, ex, 0xFFFFF000ULL, 160, 0); break;
	case 2: dm_msi_exp(c, port, ex, 0xFFFFF000ULL, 161, 1); break;
	case 3: dm_msi_exp(c, port, ex, 0xFFFFF000ULL, 162, 2); break;
	case 4: dm_msi_exp(c, port, ex, 0xFFFFF040ULL, 163, 1); break;
	case 5: dm_msi_exp(c, port, ex, DM_WLAN_F, 164, 1); break;
	case 6: dm_msi_exp(c, port, ex, DM_WLAN_F, 165, 2); break;
	case 7: dm_msi_exp(c, port, ex, 0xFFFFF000ULL, 192, 1); break;
	case 8: dm_msi_exp(c, port, ex, 0xFFFFF000ULL, 223, 1); break;
	case 9: dm_msi_exp(c, port, ex, 0xFFFFF000ULL, 191, 1); break;
	case 10: dm_dma_exp(c, ex, 0, 0, D_TCR_ON, 1, c->iova, 1); break;
	case 11: dm_dma_exp(c, ex, 253, 253, 1, 1, c->iova, 0); break;
	case 12: dm_dma_exp(c, ex, 253, 253, 1, 1, (uint64_t)c->data, 0); break;
	case 13: dm_dma_exp(c, ex, 253, 253, 0, 0, (uint64_t)c->data, 0); break;
	case 14: dm_dma_exp(c, ex, 255, 255, 1, 1, c->iova, 0); break;
	case 15: dm_dma_exp(c, ex, 255, 255, 1, 1, (uint64_t)c->data, 0); break;
	case 16: dm_dma_exp(c, ex, 255, 255, 0, 0, (uint64_t)c->data, 0); break;
	case 17: case 18: case 19: case 20: case 21: case 22: case 23: case 24: case 25: case 26:
		dm_dma_exp(c, ex, -1, 1, D_TCR_ON, 1, iovas[ex - 17], 1);
		break;
	case 27: dm_cost(c); break;
	case 28: dm_msi_exp(c, port, ex, 0xFFFFF000ULL, 166, 2 | 4); break; /* form A with the enable bit set */
	case 29: dm_msi_exp(c, port, ex, DM_WLAN_F, 167, 2 | 4); break;
	case 30: dm_msi_exp(c, port, ex, 0xFFFFF000ULL, 168, 1 | 4); break; /* form B with the enable bit set */
	/* P-B (MSI-GENERIC): table values above the 256 the kext uses; the device's data stays 200..203, the table value is the AIC index */
	case 31: dm_val = 0x100; dm_msi_exp(c, port, ex, 0xFFFFF000ULL, 200, 1 | 4); dm_val = ~0u; break;
	case 32: dm_val = 0x120; dm_msi_exp(c, port, ex, 0xFFFFF000ULL, 201, 1 | 4); dm_val = ~0u; break;
	case 33: dm_val = 0x17f; dm_msi_exp(c, port, ex, 0xFFFFF000ULL, 202, 1 | 4); dm_val = ~0u; break;
	case 34: dm_val = 0x1ff; dm_msi_exp(c, port, ex, 0xFFFFF000ULL, 203, 1 | 4); dm_val = ~0u; break;
	default:
		tfinal("TBV DMSI FAIL exp=%u stage=arg (1..34)", ex);
	}
}
