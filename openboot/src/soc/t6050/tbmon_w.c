/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* tbmon_w.c: the volatile-write half of the `tb` monitor command (TB_MON_WRITE=1 builds only): `tb h3 <port>`, `tb h4a <port>`, `tb off <port>`.
 *
 * Gates H3 (ATC PHY CIO power-up, volatile writes on the PHY config block only) and H4a (ACIO power and firmware presence) of the bring-up plan. Main core, every
 * access through the exc_guard accessors of tbmon_glue.c. Nothing here writes disk, NVRAM, NOR or a PMU non-volatile store; the only writes are:
 *   - the PMGR PS words of the port's ATC / ACIO domains (tb_pmgr_ps.c, acquire / release with reference counts; a domain that already reads "on" when the
 *     table is built is marked critical and is never lowered by `tb off`),
 *   - the PHY config block (row 39) of the port's PHY, steps A1..A8 of tb_phy_cio_seq.c and its shutdown part B.
 * Never done here: the CIO reconfig write, the ACIO M3 start (acio_hw_on), the PHY firmware start, the PHY top / MXWRAP rows (only read, after A8), the VDD_CIO rail
 * (a USB_AON domain that is off makes the command refuse). Port 1 (the debug link) is refused before any access.
 *
 * Waits: the polls are the bounded poll32 of the sequence (a hardware ready bit, a failure ceiling); the 1 us delays are the sequence's own settle times.
 * Exit path of everything powered or started here: `tb off <port>`.
 */
#include <stdarg.h>
#include <string.h>
#include "tb_phy_cio_seq.h"
#include "tb_pmgr_ps.h"
#include "tb_acio_gates.h"
#include "tb_nhi_layout.h"
#include "../../tunables.h"
#include "../../tbcore/obcm_pkt.h"
#include "../../tbcore/obcm_enum.h"
#include "../../tbcore/obcm_tunnel.h"
#include "../../tbcore/obcm_policy.h"
#include "../../tbcore/cable_word.h"
#include "../../tbcore/hpm_decode.h"
#include "../../edid_read.h"
#include "../../memory.h"
#include "../../tbsvc/tbmon_glue_int.h"
#include "../../adt.h"
#include "../../asc.h"
#include <malloc.h>
#include "../../pmgr.h"
#include "../../utils.h"
#include "../../vsprintf.h"
#include "../../dbg/dbg_config.h" /* USB_SS_DIRECT */
#ifdef USB_SS_DIRECT
#include "usb_ss_pipe.h"
#endif
#ifdef TB_DP_VIDEO
#include "tbmon_dp.h"
#endif

#define MAXDEV 40
#define MAXOWN 24
#define RECONFIG_REG 0x280620060ULL /* CIO reconfig register: read only here */
#define PS_ON(v) (((v) & 0xffu) == 0xffu)
#define PS_OFF(v) (((v) & 0xffu) == 0u)
#define OUT_RESERVE 300u /* kept free for the verdict line */

/* ---- output: trace lines are dropped when the buffer is nearly full, the verdict never ---- */
static struct {
	char *p;
	size_t cap, len;
	unsigned dropped;
	int quiet; /* m3fast flag 64: no trace of the chained h4a */
	char pend[200]; /* P0 timing: the line of a timed write, held until the next line so no console print lies between the write and its poll */
} O;

static void o_line(int final, const char *line)
{
	size_t n;

	if (!final && O.quiet)
		return;
	printf("%s\n", line); /* also on the console: a step that takes the machine down leaves its trace there */
	n = strlen(line);
	if (O.cap < 4)
		return;
	if (!final && O.len + n + 1 + OUT_RESERVE >= O.cap) {
		O.dropped++;
		return;
	}
	if (n > O.cap - 2)
		n = O.cap - 2;
	if (O.len + n + 2 > O.cap) /* a verdict that does not fit: cut the tail of the trace for it */
		O.len = O.cap - n - 2;
	memcpy(O.p + O.len, line, n);
	O.len += n;
	O.p[O.len++] = '\n';
	O.p[O.len] = 0;
}

static void o_flush(void)
{
	char held[sizeof O.pend];

	if (!O.pend[0])
		return;
	memcpy(held, O.pend, sizeof held);
	O.pend[0] = 0;
	o_line(0, held);
}

static void o_vput(int final, const char *fmt, va_list ap)
{
	char line[200];

	vsnprintf(line, sizeof line, fmt, ap);
	o_flush();
	o_line(final, line);
}

static void __attribute__((format(printf, 1, 2))) tw(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	o_vput(0, fmt, ap);
	va_end(ap);
}

static void __attribute__((format(printf, 1, 2))) tfinal(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	o_vput(1, fmt, ap);
	va_end(ap);
}

static void o_begin(char *out, size_t cap)
{
	O.p = out;
	O.cap = cap;
	O.len = 0;
	O.dropped = 0;
	if (cap)
		out[0] = 0;
	o_flush();
}

/* ---- the ops table handed to tbcore: guarded MMIO with one trace line per write ---- */
static struct {
	const char *step; /* id of the step that runs now */
	u64 t0;           /* its start */
	uint64_t fault;   /* address of the first faulted access, 0 = none; after it no write goes out and every poll fails */
	uint32_t last;    /* last value a poll read */
	/* P0 timing (plan tb5-el2 P0): a write made while `tight` is set keeps its CNTPCT and address; the next poll of that address reports the
	 * ticks from the write to the read that met the condition, with no console print in between (the write line is held, o_flush). */
	int tight, wt_valid;
	u64 wt;
	uint64_t wa;
} T;

static const char *ps_name(uint64_t a);

static unsigned long t_ns(u64 ticks)
{
	return (unsigned long)(ticks * 1000000000ull / mrs(CNTFRQ_EL0));
}

static unsigned long step_us(void)
{
	return (unsigned long)ticks_to_usecs(get_ticks() - T.t0);
}

static void set_step(const char *id)
{
	T.step = id;
	T.t0 = get_ticks();
	T.tight = 0;
}

static void set_step_tight(const char *id)
{
	set_step(id);
	T.tight = 1;
}

static uint32_t t_read32(void *ctx, uint64_t a)
{
	uint32_t v;

	(void)ctx;
	if (T.fault)
		return 0xffffffffu;
	if (tbmon_glue_rd32(a, &v)) {
		T.fault = a;
		tw("TBMON %s: read fault addr=0x%lx", T.step, (unsigned long)a);
		return 0xffffffffu;
	}
	return v;
}

static void t_write32(void *ctx, uint64_t a, uint32_t v)
{
	uint32_t rb;
	u64 t1, t2;

	(void)ctx;
	if (T.fault)
		return;
	t1 = get_ticks();
	if (tbmon_glue_wr32(a, v)) {
		T.fault = a;
		tw("TBMON %s: write fault addr=0x%lx", T.step, (unsigned long)a);
		return;
	}
	if (tbmon_glue_rd32(a, &rb)) {
		T.fault = a;
		tw("TBMON %s: readback fault addr=0x%lx", T.step, (unsigned long)a);
		return;
	}
	t2 = get_ticks();
	if (T.tight) { /* held line: rb = write + readback through the guarded accessors, in ns */
		o_flush();
		T.wt = t1;
		T.wa = a;
		T.wt_valid = 1;
		snprintf(O.pend, sizeof O.pend, "TBMON w %s 0x%lx %s wrote=0x%08x read=0x%08x %luus rb=%luns", T.step, (unsigned long)a, ps_name(a), (unsigned)v, (unsigned)rb, step_us(),
			 t_ns(t2 - t1));
		return;
	}
	tw("TBMON w %s 0x%lx wrote=0x%08x read=0x%08x %luus", T.step, (unsigned long)a, (unsigned)v, (unsigned)rb, step_us());
}

static int t_poll32(void *ctx, uint64_t a, uint32_t mask, uint32_t want, uint32_t timeout_us)
{
	u64 t = get_ticks(), end = t + (u64)timeout_us * mrs(CNTFRQ_EL0) / 1000000u + 1, tr = 0, tfirst = 0;
	uint32_t v, first = 0, n = 0;
	char tm[96];
	int timed = T.wt_valid && T.wa == a;

	(void)ctx;
	T.wt_valid = 0;
	tm[0] = 0;
	for (;;) {
		if (T.fault || tbmon_glue_rd32(a, &v)) {
			if (!T.fault)
				T.fault = a;
			tw("TBMON p %s 0x%lx fault", T.step, (unsigned long)a);
			return TB_ERR_TIMEOUT;
		}
		tr = get_ticks();
		if (!n++) {
			first = v;
			tfirst = tr;
		}
		T.last = v;
		if ((v & mask) == want)
			break;
		if (tr >= end)
			break;
	}
	if (timed) /* dt: write -> the read that met (or last missed) the condition; t1: write -> first read; per: mean ns per read */
		snprintf(tm, sizeof tm, " dt=%luns t1=%luns n=%u first=0x%08x per=%luns", t_ns(tr - T.wt), t_ns(tfirst - T.wt), (unsigned)n, (unsigned)first,
			 n > 1 ? t_ns(tr - tfirst) / (n - 1) : 0ul);
	if ((v & mask) == want) {
		tw("TBMON p %s 0x%lx mask=0x%x want=0x%x val=0x%08x ok %luus%s", T.step, (unsigned long)a, (unsigned)mask, (unsigned)want, (unsigned)v, step_us(), tm);
		return TB_OK;
	}
	tw("TBMON p %s 0x%lx mask=0x%x want=0x%x val=0x%08x TIMEOUT after %uus%s", T.step, (unsigned long)a, (unsigned)mask, (unsigned)want, (unsigned)v, (unsigned)timeout_us, tm);
	return TB_ERR_TIMEOUT;
}

static void t_delay_us(void *ctx, uint32_t us)
{
	(void)ctx;
	udelay(us);
}

static void *t_alloc(void *ctx, size_t n)
{
	(void)ctx;
	return malloc(n);
}

static void t_free(void *ctx, void *p)
{
	(void)ctx;
	free(p);
}

static void t_log(void *ctx, int level, const char *fmt, ...)
{
	char buf[120];
	va_list ap;

	(void)ctx;
	va_start(ap, fmt);
	vsnprintf(buf, sizeof buf, fmt, ap);
	va_end(ap);
	tw("TBMON log%d: %s", level, buf);
}

static const struct tb_ops g_ops = {
	.read32 = t_read32, .write32 = t_write32, .poll32 = t_poll32, .delay_us = t_delay_us, .alloc = t_alloc, .free = t_free, .log = t_log,
};

/* ---- the PMGR table: built once from the ADT records of the devices both ports need, plus their parents ---- */
struct own {
	uint16_t id;
	uint8_t port;
};
static struct {
	int ready;
	struct pmgr_dev devs[MAXDEV];
	unsigned ndevs;
	struct pmgr *pm;
	struct own own[MAXOWN];
	unsigned nown;
	uint8_t dev_held[MAXDEV]; /* this boot's tb verbs acquired and released the domain: it must read off again at the end of tb off */
	uint8_t phy_dirty[2]; /* R39 of the port's PHY was written by `tb h3` and not yet put back */
} G;

enum { ST_H3K = 1, ST_H4A = 2, ST_RCFG = 4, ST_H4B = 8, ST_M3UP = 16 }; /* steps done on the port, cleared by `tb off` */
static uint8_t st_of[2];

static int dev_ix(uint16_t id)
{
	unsigned i;

	for (i = 0; i < G.ndevs; i++)
		if (G.devs[i].id == id)
			return (int)i;
	return -1;
}

static int has_word(const char *s, const char *w)
{
	size_t n = strlen(w);

	for (; *s; s++)
		if (!strncmp(s, w, n))
			return 1;
	return 0;
}

static int add_closure(uint16_t id, unsigned depth)
{
	u64 ps;
	u8 fl;
	u16 par[4];
	struct pmgr_dev *d;
	unsigned i, k = 0;
	int ix;

	if (dev_ix(id) >= 0)
		return 0;
	if (depth > 6 || G.ndevs >= MAXDEV)
		return -1;
	if (pmgr_ps_info_id(0, id, &ps, &fl, par))
		return -1;
	ix = (int)G.ndevs++;
	d = &G.devs[ix];
	memset(d, 0, sizeof *d);
	d->id = id;
	d->ps_addr = ps;
	if (fl & 0x10u) { /* virtual record: no PS word of its own */
		d->flags |= PMGR_DEVF_NO_PS;
	} else {
		uint32_t v;

		if (tbmon_glue_rd32(ps, &v))
			return -2;
		if (PS_ON(v))
			d->flags |= PMGR_DEVF_CRITICAL; /* on before we touched anything: held on, never lowered by us */
	}
	for (i = 0; i < 4; i++)
		if (par[i] && par[i] != id)
			d->parents[k++] = par[i];
	d->nparents = (uint8_t)k;
	for (i = 0; i < k; i++) {
		int r = add_closure(G.devs[ix].parents[i], depth + 1);

		if (r)
			return r;
	}
	return 0;
}

static int node_gates(const char *path, const uint32_t **g, unsigned *n, unsigned *npower)
{
	u32 len = 0;
	int off = adt_path_offset(adt, path);
	const void *p;

	if (off < 0)
		return -1;
	p = adt_getprop(adt, off, "clock-gates", &len);
	if (!p || len < 4)
		return -1;
	*g = p;
	*n = len / 4;
	if (npower) {
		u32 pl = 0;

		*npower = adt_getprop(adt, off, "power-gates", &pl) ? pl / 4 : 0;
	}
	return 0;
}

static const char *dev_name(uint16_t id)
{
	static struct pmgr_desc d;

	return pmgr_dev_describe(id, &d) ? "?" : d.name;
}

/* P0 timing: name of the table device whose PS word is at a ("-" for any other address) */
static const char *ps_name(uint64_t a)
{
	unsigned i;

	if (a == RECONFIG_REG)
		return "reconfig";
	for (i = 0; G.ready && i < G.ndevs; i++)
		if (!(G.devs[i].flags & PMGR_DEVF_NO_PS) && G.devs[i].ps_addr == a)
			return dev_name(G.devs[i].id);
	return "-";
}

/* Build the table and the pmgr once: PHY gates 0..2 (USB_AON_V, COMMON, PHYMXWRAP) and ACIO gates 0..3 of ports 2 and 3. 0 or a negative reason. */
static int w_init(void)
{
	unsigned port;
	struct pmgr_cfg cfg;

	if (G.ready)
		return 0;
	G.ndevs = 0;
	for (port = 2; port <= 3; port++) {
		char path[32];
		const uint32_t *g;
		unsigned n, np, k;

		snprintf(path, sizeof path, "/arm-io/atc-phy%u", port - 1);
		if (!node_gates(path, &g, &n, NULL))
			for (k = 0; k < 3 && k < n; k++)
				if ((g[k] >> 28) || add_closure((uint16_t)g[k], 0))
					return -1;
		snprintf(path, sizeof path, "/arm-io/acio%u", port - 1);
		if (!node_gates(path, &g, &n, &np))
			for (k = 0; k < 4 && k < n; k++)
				if ((g[k] >> 28) || add_closure((uint16_t)g[k], 0))
					return -1;
	}
	for (unsigned i = 0; i < G.ndevs; i++) /* the VDD_CIO rail toggle is not done here: a USB_AON domain that is off is not ours to power */
		if (!(G.devs[i].flags & (PMGR_DEVF_NO_PS | PMGR_DEVF_CRITICAL)) && has_word(dev_name(G.devs[i].id), "USB_AON"))
			return -3;
	/* apciec<port-1> (the PCIe tunnel root of the port, tb pcie): its gates join the table only when their closure needs nothing the
	 * check above refuses; otherwise they stay out and tb pcie reports the gate as missing. */
	for (port = 2; port <= 3; port++) {
		char path[32];
		const uint32_t *g;
		unsigned n, k, keep = G.ndevs, i, bad = 0;

		snprintf(path, sizeof path, "/arm-io/apciec%u", port - 1);
		if (node_gates(path, &g, &n, NULL))
			continue;
		for (k = 0; k < n && k < 4 && !bad; k++)
			if ((g[k] >> 28) || add_closure((uint16_t)g[k], 0))
				bad = 1;
		for (i = keep; i < G.ndevs && !bad; i++)
			if (!(G.devs[i].flags & (PMGR_DEVF_NO_PS | PMGR_DEVF_CRITICAL)) && has_word(dev_name(G.devs[i].id), "USB_AON"))
				bad = 1;
		if (bad)
			G.ndevs = keep;
	}
	{ /* dptx0-aux (tb dpaux): its clock gate GLOBAL_AUX_HPD_0 joins the table on the same terms as the apciec gates */
		const uint32_t *g;
		unsigned n, keep = G.ndevs, i, bad = 0;

		if (!node_gates("/arm-io/dptx0-aux", &g, &n, NULL) && n) {
			if ((g[0] >> 28) || add_closure((uint16_t)g[0], 0))
				bad = 1;
			for (i = keep; i < G.ndevs && !bad; i++)
				if (!(G.devs[i].flags & (PMGR_DEVF_NO_PS | PMGR_DEVF_CRITICAL)) && has_word(dev_name(G.devs[i].id), "USB_AON"))
					bad = 1;
			if (bad)
				G.ndevs = keep;
		}
	}
	memset(&cfg, 0, sizeof cfg);
	cfg.devs = G.devs;
	cfg.ndevs = G.ndevs;
	if (pmgr_create(&g_ops, &cfg, &G.pm) != TB_OK)
		return -4;
	G.ready = 1;
	return 0;
}

static const char *init_why(int r)
{
	return r == -1 ? "adt-or-pmgr-record" : r == -2 ? "ps-read-fault" : r == -3 ? "usb_aon-off-vdd_cio-not-done-here" : "pmgr-table";
}

static int own_push(uint16_t id, unsigned port)
{
	if (G.nown >= MAXOWN)
		return -1;
	G.own[G.nown].id = id;
	G.own[G.nown].port = (uint8_t)port;
	G.nown++;
	return 0;
}

/* Take one reference on the gate and show its PS word: 0 when the word reads on afterwards. */
static int power_gate(unsigned port, uint16_t id, uint32_t *ps_out)
{
	int ix = dev_ix(id), r;
	uint32_t v = 0, before = 0;
	const struct pmgr_dev *d;

	*ps_out = 0;
	if (ix < 0)
		return -1;
	d = &G.devs[ix];
	set_step_tight("pmgr");
	if (!(d->flags & PMGR_DEVF_NO_PS))
		tbmon_glue_rd32(d->ps_addr, &before);
	r = pmgr_acquire(G.pm, id, PMGR_RUN);
	if (r != TB_OK)
		return -2;
	if (own_push(id, port)) {
		(void)pmgr_release(G.pm, id, PMGR_RUN);
		return -5;
	}
	if (!(d->flags & PMGR_DEVF_NO_PS) && tbmon_glue_rd32(d->ps_addr, &v)) {
		T.fault = d->ps_addr;
		return -3;
	}
	*ps_out = v;
	tw("TBMON pmgr %s id=%u ps=0x%lx before=0x%08x after=0x%08x %s", dev_name(id), (unsigned)id, (unsigned long)d->ps_addr, (unsigned)before, (unsigned)v,
	   (d->flags & PMGR_DEVF_NO_PS) ? "virtual" : (d->flags & PMGR_DEVF_CRITICAL) ? "was-on" : "powered-by-us");
	return (d->flags & PMGR_DEVF_NO_PS) || PS_ON(v) ? 0 : -4;
}

/* ---- PHY side ---- */
struct phy_ctx {
	uint64_t mx_ps; /* PS word address of PHYMXWRAP */
	unsigned port;
};

static int hook_mxwrap(void *ctx, int on)
{
	const struct phy_ctx *c = ctx;
	uint32_t v;

	if (!on) { /* S1: PHYMXWRAP is put back by `tb off`, after the PHY is down */
		tw("TBMON S1: PHYMXWRAP stays until tb off");
		return TB_OK;
	}
	if (tbmon_glue_rd32(c->mx_ps, &v)) {
		T.fault = c->mx_ps;
		return TB_ERR_INVAL;
	}
	tw("TBMON A6: PHYMXWRAP ps=0x%08x", (unsigned)v);
	return PS_ON(v) ? TB_OK : TB_ERR_INVAL;
}

static void hook_step(void *ctx, const char *id)
{
	(void)ctx;
	set_step(id);
}

static int adt_row(const int *trace, unsigned row, uint64_t *pa, uint32_t *len)
{
	u64 a, s;

	if (adt_get_reg(adt, (int *)trace, "reg", (int)row, &a, &s) < 0)
		return -1;
	*pa = a;
	*len = (uint32_t)s;
	return 0;
}

/* Fill the PHY config of the port: rows 2, 38 and 39 of atc-phy<port-1> and reg[1] of acio-phy-cpu<port-1>. */
static int phy_cfg(unsigned port, struct tb_phy_cio_cfg *cfg, uint64_t *cpu1, uint16_t *mx_id, uint64_t *mx_ps)
{
	char path[40];
	int trace[8], ctr[8], off;
	const uint32_t *g;
	unsigned n, ix;

	memset(cfg, 0, sizeof *cfg);
	cfg->ops = &g_ops;
	cfg->phy_index = port - 1;
	snprintf(path, sizeof path, "/arm-io/atc-phy%u", port - 1);
	off = adt_path_offset_trace(adt, path, trace);
	if (off < 0 || adt_row(trace, TB_PHY_ROW_TOP, &cfg->row_pa[TB_PHY_ROW_TOP], &cfg->row_len[TB_PHY_ROW_TOP]) ||
	    adt_row(trace, TB_PHY_ROW_MXWRAP, &cfg->row_pa[TB_PHY_ROW_MXWRAP], &cfg->row_len[TB_PHY_ROW_MXWRAP]) ||
	    adt_row(trace, TB_PHY_ROW_CFG, &cfg->row_pa[TB_PHY_ROW_CFG], &cfg->row_len[TB_PHY_ROW_CFG]))
		return -1;
	snprintf(path, sizeof path, "/arm-io/acio-phy-cpu%u", port - 1);
	if (adt_path_offset_trace(adt, path, ctr) < 0 || adt_get_reg(adt, ctr, "reg", 1, (u64 *)cpu1, NULL) < 0)
		return -2;
	snprintf(path, sizeof path, "/arm-io/atc-phy%u", port - 1);
	if (node_gates(path, &g, &n, NULL) || n < 3)
		return -3;
	*mx_id = (uint16_t)g[2];
	ix = (unsigned)dev_ix(*mx_id);
	if ((int)ix < 0)
		return -3;
	*mx_ps = G.devs[ix].ps_addr;
	return 0;
}

/* n = 2: only +0x0 and +0x4 (always readable); n = 4: also +0x8 and +0x2c (only with COMMON on) */
static int r39_words(const struct tb_phy_cio_cfg *cfg, const char *tag, uint32_t w[4], unsigned n)
{
	static const uint32_t off[4] = {0x0, 0x4, 0x8, 0x2c};
	unsigned i;

	for (i = 0; i < n; i++)
		if (tbmon_glue_rd32(cfg->row_pa[TB_PHY_ROW_CFG] + off[i], &w[i])) {
			T.fault = cfg->row_pa[TB_PHY_ROW_CFG] + off[i];
			return -1;
		}
	if (n < 4) {
		tw("TBMON %s R39 +0=0x%x +4=0x%x", tag, (unsigned)w[0], (unsigned)w[1]);
		return 0;
	}
	tw("TBMON %s R39 +0=0x%x +4=0x%x +8=0x%x +2c=0x%x", tag, (unsigned)w[0], (unsigned)w[1], (unsigned)w[2], (unsigned)w[3]);
	return 0;
}

static const char *ack_key(const char *step)
{
	return !strcmp(step, "A1p") ? "pu-ack-missing:bit0" : !strcmp(step, "A3p") ? "pu-ack-missing:bit1" : !strcmp(step, "A7p") ? "pu-ack-missing:bit8" : "pu-error";
}

static int port_ok(unsigned port, const char *gate)
{
	if (port == 1) {
		tfinal("TBV %s FAIL refused=port1", gate);
		return 0;
	}
	if (port != 2 && port != 3) {
		tfinal("TBV %s FAIL refused=port%u (2 or 3 only)", gate, port);
		return 0;
	}
	return 1;
}

static void reset_run(void)
{
	T.fault = 0;
	T.last = 0;
	T.wt_valid = 0;
	set_step("start");
}

/* ---- tb h3 ---- */
static void cmd_h3(unsigned port, int keep)
{
	struct phy_ctx pc;
	struct tb_phy_cio_cfg cfg;
	struct tb_phy_cio phy;
	uint64_t cpu1;
	uint16_t mx_id;
	uint32_t w[4], v, ps = 0, top[3], mx40, cpu44;
	const char *key;
	int r, i;
	unsigned ix = port - 2;
	static const uint32_t top_off[3] = {0x6c, 0x78, 0x260};

	if (!port_ok(port, "H3"))
		return;
	reset_run();
	if ((r = w_init())) {
		tfinal("TBV H3 FAIL step=init why=%s", init_why(r));
		return;
	}
	if (phy_cfg(port, &cfg, &cpu1, &mx_id, &pc.mx_ps)) {
		tfinal("TBV H3 FAIL step=adt why=phy-rows");
		return;
	}
	pc.port = port;
	cfg.hooks.ctx = &pc;
	cfg.hooks.mxwrap_power = hook_mxwrap;
	cfg.hooks.step = hook_step;
	tw("TBMON h3: port=%u phy=atc-phy%u r39=0x%lx r2=0x%lx r38=0x%lx cpu_reg1=0x%lx", port, port - 1, (unsigned long)cfg.row_pa[TB_PHY_ROW_CFG],
	   (unsigned long)cfg.row_pa[TB_PHY_ROW_TOP], (unsigned long)cfg.row_pa[TB_PHY_ROW_MXWRAP], (unsigned long)cpu1);
	if (tb_phy_cio_init(&phy, &cfg) != TB_OK) {
		tfinal("TBV H3 FAIL step=init why=phy-cfg");
		return;
	}
	if (r39_words(&cfg, "pre", w, 2)) {
		tfinal("TBV H3 FAIL step=pre fault=0x%lx", (unsigned long)T.fault);
		return;
	}
	if (tb_phy_cio_probe(&phy) != TB_PHY_OFF) { /* expected 0x4 / 0x100 / 0x1800 / 0x1: anything else is not a state this step may start from */
		tfinal("TBV H3 FAIL step=pre r39=0x%x/0x%x not-off (run tb off %u first)", (unsigned)w[0], (unsigned)w[1], port);
		return;
	}
	for (i = 0; i < 3; i++) { /* USB_AON_V, COMMON, PHYMXWRAP of atc-phy<N> */
		char path[32];
		const uint32_t *g;
		unsigned n;

		snprintf(path, sizeof path, "/arm-io/atc-phy%u", port - 1);
		node_gates(path, &g, &n, NULL);
		if ((r = power_gate(port, (uint16_t)g[i], &ps))) {
			tfinal("TBV H3 FAIL step=pmgr gate=%s r=%d ps=0x%08x (run tb off %u)", dev_name((uint16_t)g[i]), r, (unsigned)ps, port);
			return;
		}
	}
	G.phy_dirty[ix] = 1;
	r = tb_phy_cio_powerup_rst(&phy);
	if (r || T.fault) {
		const char *st = phy.fail_step ? phy.fail_step : T.step;

		tfinal("TBV H3 FAIL step=%s %s last=0x%08x r=%d%s (R39 left as is, run tb off %u)", st, ack_key(st), (unsigned)T.last, r, T.fault ? " fault" : "", port);
		return;
	}
	for (i = 0; i < 3; i++) { /* the top row: readable only after A8 (never retried) */
		set_step("R2");
		if (tbmon_glue_rd32(cfg.row_pa[TB_PHY_ROW_TOP] + top_off[i], &top[i])) {
			tfinal("TBV H3 FAIL top=abort addr=0x%lx (R39 left as is, run tb off %u)", (unsigned long)(cfg.row_pa[TB_PHY_ROW_TOP] + top_off[i]), port);
			return;
		}
		tw("TBMON h3: R2+0x%x=0x%08x", (unsigned)top_off[i], (unsigned)top[i]);
	}
	if (tbmon_glue_rd32(cfg.row_pa[TB_PHY_ROW_MXWRAP] + 0x40, &mx40)) {
		tfinal("TBV H3 FAIL mx=abort addr=0x%lx (R39 left as is, run tb off %u)", (unsigned long)(cfg.row_pa[TB_PHY_ROW_MXWRAP] + 0x40), port);
		return;
	}
	tw("TBMON h3: R38+0x40=0x%08x", (unsigned)mx40);
	if (tbmon_glue_rd32(cpu1 + 0x44, &cpu44)) {
		tfinal("TBV H3 FAIL mx=abort addr=0x%lx (R39 left as is, run tb off %u)", (unsigned long)(cpu1 + 0x44), port);
		return;
	}
	tw("TBMON h3: acio-phy-cpu reg1+0x44=0x%08x", (unsigned)cpu44);
	if (keep) { /* h3k: leave the PHY up for the ACIO window steps; tb off runs part B */
		st_of[ix] |= ST_H3K;
		tfinal("TBV H3K PASS pu=ok tnbl=%u phy=left-up (tb off %u tears it down)", (unsigned)((top[2] >> 10) & 1u), port);
		return;
	}
	r = tb_phy_cio_down_partb(&phy); /* part B: R39 and PMGR only, the MBI step is skipped */
	key = phy.fail_step ? phy.fail_step : "";
	if (r39_words(&cfg, "post", w, 4) || tb_phy_cio_probe(&phy) != TB_PHY_OFF || r || T.fault) {
		tfinal("TBV H3 FAIL teardown=%s r=%d r39=0x%x/0x%x (run tb off %u)", key[0] ? key : "state", r, (unsigned)w[0], (unsigned)w[1], port);
		return;
	}
	G.phy_dirty[ix] = 0;
	v = (top[2] >> 10) & 1u; /* UC_TNBL_DONE, bit 10 of R2+0x260 */
	tfinal("TBV H3 PASS pu=ok top=readable mx=readable tnbl=%u teardown=ok", (unsigned)v);
}

/* ---- tb h4a ---- */
static const struct {
	uint64_t text, data; /* first word of the preloaded firmware segments __TEXT and __DATA */
} fw_win[2] = {
	{0x2a9000000ULL, 0x2a9080000ULL}, /* port 2: both named by the plan */
	{0x381000000ULL, 0x381080000ULL}, /* port 3: "same layout", INFERRED */
};

static int h4a_chain; /* set by m3fast flag 64: no verdict, the caller carries on */
static void cmd_h4a(unsigned port, int peek)
{
	static const unsigned order[4] = {ACIO_D_CIO, ACIO_D_PCIE, ACIO_D_USB, ACIO_D_AUSS}; /* macOS order: on(d0), on(d1), on(d2), on(d4) */
	static const char *const suffix[4] = {"CIO", "CIO_PCIE", "CIO_USB", "CIO_AUSS"};
	char path[32], want[24], verdict[200];
	const uint32_t *g;
	unsigned n, np, k;
	uint32_t ps = 0, rc, d0;
	int r;
	uint16_t id[4];

	if (!port_ok(port, "H4a"))
		return;
	reset_run();
	if ((r = w_init())) {
		tfinal("TBV H4a FAIL stage=init why=%s", init_why(r));
		return;
	}
	snprintf(path, sizeof path, "/arm-io/acio%u", port - 1);
	if (node_gates(path, &g, &n, &np) || np < 4) { /* the d -> clock-gate remap of acio_d_to_clock_index holds for power-gates >= 4 only */
		tfinal("TBV H4a FAIL stage=map why=%s", np < 4 ? "power-gates-lt-4" : "no-clock-gates");
		return;
	}
	/* Instance choice: port 2 -> acio1 and port 3 -> acio2 (plan 1a, section 3, hpm1/hpm2 acio-parent chain, CONFIRMED; port 1 = acio0 is the debug link). It is cross-checked
	 * by name below: the gate that the macOS order selects must be named ATC<port-1>_<suffix> in the PMGR records. */
	tw("TBMON h4a: port=%u -> %s (acio instance %u, plan 1a section 3), %u clock-gates, %u power-gates", port, path, port - 1, n, np);
	for (k = 0; k < 4; k++) {
		uint32_t gid;

		if (acio_d_gate_id(g, n, np, order[k], &gid) != TB_OK || (gid >> 28)) {
			tfinal("TBV H4a FAIL stage=map why=gate-d%u", order[k]);
			return;
		}
		id[k] = (uint16_t)gid;
		snprintf(want, sizeof want, "ATC%u_%s", port - 1, suffix[k]);
		if (strcmp(dev_name(id[k]), want)) {
			tfinal("TBV H4a FAIL stage=map why=name-mismatch d%u id=%u name=%s want=%s", order[k], (unsigned)id[k], dev_name(id[k]), want);
			return;
		}
		tw("TBMON h4a: d%u -> id=%u %s", order[k], (unsigned)id[k], want);
	}
	for (k = 0; k < 4; k++) {
		if ((r = power_gate(port, id[k], &ps))) {
			tfinal("TBV H4a FAIL stage=power gate=%s r=%d ps=0x%08x (run tb off %u)", dev_name(id[k]), r, (unsigned)ps, port);
			return;
		}
		tw("TBMON h4a: on %s ps=0x%08x", dev_name(id[k]), (unsigned)ps);
	}
	if (tbmon_glue_rd32(RECONFIG_REG, &rc)) {
		tfinal("TBV H4a FAIL fault=0x%lx", (unsigned long)RECONFIG_REG);
		return;
	}
	tw("TBMON h4a: reconfig=0x%08x (read only; no reconfig write, no M3 start)", (unsigned)rc);
	st_of[port - 2] |= ST_H4A;
	if (h4a_chain)
		return;
	if (!peek) { /* 2026-12-05 hardware: the __TEXT read at 0x2a9000000 right after these four gates took a synchronous external abort + SError */
		tfinal("TBV H4a PASS stage=power reconfig=0x%08x (firmware window not read; tb h4p %u reads it)", (unsigned)rc, port);
		return;
	}
	/* the verdict line of the read-only check: PS word of the port's CIO domain, reconfig busy bit, first word of __TEXT */
	if (tbmon_fwpeek(tbmon_glue_plat(), port, verdict, sizeof verdict) != TBMON_PASS) {
		tfinal("%.*s (run tb off %u)", (int)strlen(verdict) - (verdict[0] && verdict[strlen(verdict) - 1] == '\n' ? 1 : 0), verdict, port);
		return;
	}
	if (tbmon_glue_rd32(fw_win[port - 2].data, &d0)) {
		tfinal("TBV H4a FAIL fault=0x%lx (run tb off %u)", (unsigned long)fw_win[port - 2].data, port);
		return;
	}
	tw("TBMON h4a: __DATA 0x%lx first word=0x%08x", (unsigned long)fw_win[port - 2].data, (unsigned)d0);
	tfinal("%.*s", (int)strlen(verdict) - (verdict[0] && verdict[strlen(verdict) - 1] == '\n' ? 1 : 0), verdict);
}


/* ---- tb rcfg: the CIO reconfig edge only (macOS order: PHY in CIO mode, CIO domains on, then this) ---- */
static void cmd_rcfg(unsigned port)
{
	uint32_t v = 0;

	if (!port_ok(port, "RCFG"))
		return;
	reset_run();
	set_step("rcfg-idle");
	if (t_poll32(NULL, RECONFIG_REG, 0x8, 0, 1000000)) {
		tfinal("TBV RCFG FAIL stage=idle reconfig=0x%08x", (unsigned)T.last);
		return;
	}
	set_step_tight("rcfg-w");
	t_write32(NULL, RECONFIG_REG, 0x4);
	set_step("rcfg-done");
	if (T.fault || t_poll32(NULL, RECONFIG_REG, 0x8, 0, 10000000)) {
		tfinal("TBV RCFG FAIL stage=done reconfig=0x%08x%s", (unsigned)T.last, T.fault ? " fault" : "");
		return;
	}
	tbmon_glue_rd32(RECONFIG_REG, &v);
	st_of[port - 2] |= ST_RCFG;
	tfinal("TBV RCFG PASS reconfig=0x%08x us=%lu", (unsigned)v, step_us());
}

/* ---- tb h4b / tb h5: M3 start check and ring 0 of the NHI (volatile writes only; polls are bounded failure ceilings) ---- */
#define ACIO_RC 0xac0000ULL      /* rc block, window offset (plan: 0x2a9ac0000 on port 2) */
#define ACIO_CPU_CTL 0x100044ULL /* CPU_CONTROL, window offset (0x2a9100044 on port 2); read only */
#define ACIO_DART 0xa80000ULL
#define ACIO_NHI 0xf00000ULL
#define RC_FWRDY_MASK 0x7f000000u /* FW_READY: word +0xa8 bits 30:24 == 1 */
#define RC_FWRDY 0x01000000u
#define FW_READY_US 15000000u     /* provisional ceiling (plan H4b): log elapsed, stop here */
#define RC_START 0x2u             /* rc+0x0c = 2 | LSTX level; the LSTX GPIO is not touched here, so the "no cable" value 2 is written */
#define D_TCR 0x1000u
#define D_TTBR 0x1400u
#define D_ENS 0xc00u
#define D_TLB 0x80u
#define D_ERR 0x40u
#define D_PROT 0x200u
#define D_TCR_ON 0x9u             /* TRANSLATE | the 4-level bit, as usbpt_dart.h */
#define H5_SZ 0x4000u
#define H5_NENT 8u
#define H5_FRAME 256u
#define H5_TXD 0x000u
#define H5_RXD 0x100u
#define H5_TXB 0x200u
#define H5_RXB 0x400u             /* + 256 * i */
#define H5_NRX 4u
#define H5_SID_TX 0x0u
#define H5_SID_RX 0x10u
static struct h5ctx {
	int active, tx_on, rx_on;
	unsigned sids; /* bit 0: TX sid programmed, bit 1: RX sid programmed */
	uint64_t win, nhi, dart, iova;
	void *tbl[3], *data;
} H5[2];
static int en_valid[2]; /* tb enum: its ring bookkeeping is set up on these rings (cleared by the h5 undo) */

static int p0chk_hit(uint64_t a, uint32_t v); /* tb p0chk section: 1 = the write was refused by the page-0 allowlist and is skipped */

static void w32(uint64_t a, uint32_t v)
{
	if (T.fault)
		return;
	if (p0chk_hit(a, v))
		return;
	if (tbmon_glue_wr32(a, v)) {
		T.fault = a;
		tw("TBMON %s: write fault addr=0x%lx", T.step, (unsigned long)a);
	}
}

static int need_state(unsigned port, unsigned bits, const char *gate)
{
	unsigned miss = bits & ~st_of[port - 2];

	if (miss) {
		tfinal("TBV %s FAIL stage=state missing=0x%x (h3k=1 h4a=2 rcfg=4 h4b=8; run those first)", gate, miss);
		return 0;
	}
	return 1;
}

static void cmd_h4b(unsigned port)
{
	uint64_t win, rc;
	uint32_t r0, r0c, ra8, cpu, hop, v = 0;
	unsigned ix = port - 2;
	const char *how = "written";

	if (!port_ok(port, "H4b") || (reset_run(), !need_state(port, ST_H3K | ST_H4A | ST_RCFG, "H4b")))
		return;
	win = fw_win[ix].text;
	rc = win + ACIO_RC;
	r0 = t_read32(NULL, rc);
	r0c = t_read32(NULL, rc + 0xc);
	ra8 = t_read32(NULL, rc + 0xa8);
	cpu = t_read32(NULL, win + ACIO_CPU_CTL);
	hop = t_read32(NULL, win + ACIO_NHI);
	tw("TBMON h4b: rc+0x0=0x%08x rc+0x0c=0x%08x rc+0xa8=0x%08x cpu_control=0x%08x nhi+0=0x%08x", (unsigned)r0, (unsigned)r0c, (unsigned)ra8, (unsigned)cpu, (unsigned)hop);
	if (T.fault) {
		tfinal("TBV H4b FAIL stage=read fault=0x%lx", (unsigned long)T.fault);
		return;
	}
	if ((ra8 & RC_FWRDY_MASK) == RC_FWRDY && (cpu & 0x10)) {
		tw("TBMON h4b: already-ready (FW_READY and CPU_CONTROL RUN); nothing written");
		how = "already-ready";
		v = ra8;
	} else if ((ra8 & RC_FWRDY_MASK) == RC_FWRDY) {
		tw("TBMON h4b: FW_READY retained but CPU_CONTROL RUN clear (cpu_control=0x%08x): STALE, M3 not proven running; nothing written, h5 bit5 starts it", (unsigned)cpu);
		how = "stale-ready-cpu-not-running";
		v = ra8;
	} else {
		set_step("start");
		tw("TBMON h4b: rc+0x0c = 0x%x (2|LSTX, LSTX GPIO not driven), poll rc+0xa8 & 0x%08x == 0x%08x, ceiling %us", RC_START, RC_FWRDY_MASK, RC_FWRDY, FW_READY_US / 1000000u);
		t_write32(NULL, rc + 0xc, RC_START);
		if (T.fault || t_poll32(NULL, rc + 0xa8, RC_FWRDY_MASK, RC_FWRDY, FW_READY_US)) {
			tfinal("TBV H4b FAIL stage=fwready fwstate=0x%08x rc+0x0c=0x%08x cpu_control=0x%08x%s", (unsigned)T.last, (unsigned)t_read32(NULL, rc + 0xc), (unsigned)t_read32(NULL, win + ACIO_CPU_CTL),
			       T.fault ? " fault" : "");
			return;
		}
		v = T.last;
	}
	st_of[ix] |= ST_H4B;
	tfinal("TBV H4b PASS reconfig=ok fwstate=0x%08x hop_count=%u mbox_hello=na start=%s us=%lu", (unsigned)v, (unsigned)(hop & 0x7ff), how, step_us());
}

static uint64_t d_tbl(uint64_t pa) { return ((pa >> 4) & 0x3ffffffc00ULL) | 1; }
static uint64_t d_leaf(uint64_t pa) { return (0xfffULL << 40) | d_tbl(pa); }

/* One stream: TTBR -> the shared L0, TCR on, enable-streams, flush. 0 or a negative code; the values are printed. */
static int dart_sid_on(uint64_t dart, unsigned sid, uint64_t l0, const char *tag)
{
	uint32_t ttbr, tcr, ens, prot, want = (uint32_t)(((l0 >> 14) << 2) | 1);

	ttbr = t_read32(NULL, dart + D_TTBR + 4 * sid);
	tcr = t_read32(NULL, dart + D_TCR + 4 * sid);
	ens = t_read32(NULL, dart + D_ENS + 4 * (sid / 32));
	prot = t_read32(NULL, dart + D_PROT);
	tw("TBMON h5: dart %s sid=0x%x before: ttbr=0x%08x tcr=0x%08x enable=0x%08x protect=0x%08x", tag, sid, (unsigned)ttbr, (unsigned)tcr, (unsigned)ens, (unsigned)prot);
	if (T.fault)
		return -1;
	if (ttbr & 1)
		return -2; /* a table is already there (not ours): never modified */
	w32(dart + D_TTBR + 4 * sid, want);
	w32(dart + D_TCR + 4 * sid, D_TCR_ON);
	w32(dart + D_ENS + 4 * (sid / 32), 1u << (sid % 32));
	w32(dart + D_TLB, 0x100u | sid);
	if (T.fault || t_poll32(NULL, dart + D_TLB, 0x80000000u, 0, 1000))
		return -3;
	ttbr = t_read32(NULL, dart + D_TTBR + 4 * sid);
	tcr = t_read32(NULL, dart + D_TCR + 4 * sid);
	tw("TBMON h5: dart %s sid=0x%x wrote ttbr=0x%08x tcr=0x%08x, reads ttbr=0x%08x tcr=0x%08x", tag, sid, (unsigned)want, D_TCR_ON, (unsigned)ttbr, (unsigned)tcr);
	return ttbr == want && (tcr & D_TCR_ON) == D_TCR_ON ? 0 : -4;
}

static void dart_sid_off(uint64_t dart, unsigned sid)
{
	w32(dart + D_TCR + 4 * sid, 0);
	w32(dart + D_TTBR + 4 * sid, 0);
	w32(dart + D_TLB, 0x100u | sid);
	t_poll32(NULL, dart + D_TLB, 0x80000000u, 0, 1000);
}

static void h5_regs(const struct h5ctx *c, unsigned long *tx_idx, unsigned long *rx_idx, uint32_t *derr)
{
	*tx_idx = t_read32(NULL, c->nhi + nhi_tx_desc(0) + NHI_DESC_INDEX);
	*rx_idx = t_read32(NULL, c->nhi + nhi_rx_desc(0) + NHI_DESC_INDEX);
	*derr = t_read32(NULL, c->dart + D_ERR);
}

static int h5_ring0; /* set by tb ring0: needs m3up instead of h4b, and runs the tunables (step 12) */

static unsigned h5_var; /* "tb h5vN <port>" selects experiment N; plain "tb h5" is 0 */
#define H5V_RAW 0x100u /* "tb ring0raw": both ring-0 controls with bit 30 (raw), as the macOS control path sets them; plain ring0 keeps ENABLE only */

/* one-shot raw dump of everything that could say why ring 0 stays silent */
static void h5_dump(const struct h5ctx *c, const char *tag)
{
	unsigned i;
	const volatile uint32_t *dw;

	dc_civac_range(c->data, H5_SZ);
	dw = (const volatile uint32_t *)c->data;
	tw("TBMON h5 %s: irq lo=0x%08x hi=0x%08x enable=0x%08x", tag, (unsigned)t_read32(NULL, c->nhi + NHI_IRQ_STATUS_LO), (unsigned)t_read32(NULL, c->nhi + NHI_IRQ_STATUS_HI),
	   (unsigned)t_read32(NULL, c->nhi + NHI_IRQ_ENABLE));
	for (i = 0; i < 2; i++) {
		uint64_t d = i ? nhi_rx_desc(0) : nhi_tx_desc(0), k = i ? nhi_rx_ctrl(0) : nhi_tx_ctrl(0);

		tw("TBMON h5 %s: %s desc dva=%08x:%08x idx=%08x size=%08x | ctrl flags=%08x +4=%08x +8=%08x status=%08x", tag, i ? "rx" : "tx", (unsigned)t_read32(NULL, c->nhi + d + 4),
		   (unsigned)t_read32(NULL, c->nhi + d), (unsigned)t_read32(NULL, c->nhi + d + 8), (unsigned)t_read32(NULL, c->nhi + d + 12), (unsigned)t_read32(NULL, c->nhi + k),
		   (unsigned)t_read32(NULL, c->nhi + k + 4), (unsigned)t_read32(NULL, c->nhi + k + 8), (unsigned)t_read32(NULL, c->nhi + k + 12));
	}
	tw("TBMON h5 %s: txdesc0 %08x %08x %08x %08x | frame %08x %08x %08x %08x", tag, (unsigned)dw[H5_TXD / 4], (unsigned)dw[H5_TXD / 4 + 1], (unsigned)dw[H5_TXD / 4 + 2], (unsigned)dw[H5_TXD / 4 + 3],
	   (unsigned)dw[H5_TXB / 4], (unsigned)dw[H5_TXB / 4 + 1], (unsigned)dw[H5_TXB / 4 + 2], (unsigned)dw[H5_TXB / 4 + 3]);
	for (i = 0; i < H5_NRX; i++)
		tw("TBMON h5 %s: rxdesc%u %08x %08x %08x %08x | buf %08x %08x %08x %08x", tag, i, (unsigned)dw[H5_RXD / 4 + 4 * i], (unsigned)dw[H5_RXD / 4 + 4 * i + 1], (unsigned)dw[H5_RXD / 4 + 4 * i + 2],
		   (unsigned)dw[H5_RXD / 4 + 4 * i + 3], (unsigned)dw[(H5_RXB + H5_FRAME * i) / 4], (unsigned)dw[(H5_RXB + H5_FRAME * i) / 4 + 1], (unsigned)dw[(H5_RXB + H5_FRAME * i) / 4 + 2],
		   (unsigned)dw[(H5_RXB + H5_FRAME * i) / 4 + 3]);
	tw("TBMON h5 %s: dart err=%08x +44=%08x +48=%08x +4c=%08x +50=%08x +54=%08x tx ttbr=%08x tcr=%08x rx ttbr=%08x tcr=%08x ens=%08x", tag, (unsigned)t_read32(NULL, c->dart + 0x40),
	   (unsigned)t_read32(NULL, c->dart + 0x44), (unsigned)t_read32(NULL, c->dart + 0x48), (unsigned)t_read32(NULL, c->dart + 0x4c), (unsigned)t_read32(NULL, c->dart + 0x50),
	   (unsigned)t_read32(NULL, c->dart + 0x54), (unsigned)t_read32(NULL, c->dart + D_TTBR + 4 * H5_SID_TX), (unsigned)t_read32(NULL, c->dart + D_TCR + 4 * H5_SID_TX),
	   (unsigned)t_read32(NULL, c->dart + D_TTBR + 4 * H5_SID_RX), (unsigned)t_read32(NULL, c->dart + D_TCR + 4 * H5_SID_RX), (unsigned)t_read32(NULL, c->dart + D_ENS));
}

/* macOS applies these ADT tunables (applyTunables, table of 10) at the end of enableEmbeddedCPU, after the M3 reported ready; rows: 0 = NHI, 1 = rc, 2 = hbw fabric, 3 = lbw fabric */
static void h5_tunables(unsigned port)
{
	static const struct { const char *prop; int row; uint32_t base; } t[] = {
		{"top_tunables", 1, 0},
		{"hbw_fabric_tunables", 2, 0},
		{"lbw_fabric_tunables", 3, 0},
		{"hi_up_tx_desc_fabric_tunables", 0, 0xe8000},
		{"hi_up_tx_data_fabric_tunables", 0, 0xec000},
		{"hi_up_rx_desc_fabric_tunables", 0, 0xf0000},
		{"hi_up_wr_fabric_tunables", 0, 0xf4000},
		{"hi_up_merge_fabric_tunables", 0, 0xf8000},
		{"hi_dn_merge_fabric_tunables", 0, 0xfc000},
		{"fw_int_ctl_management_tunables", 0, 0x4000},
	};
	char path[32];
	int trace[8], off, r;
	uint64_t pa;
	unsigned i;

	snprintf(path, sizeof path, "/arm-io/acio%u", port - 1);
	off = adt_path_offset_trace(adt, path, trace);
	if (off < 0) {
		tw("TBMON h5: tunables: no ADT node %s", path);
		return;
	}
	for (i = 0; i < sizeof t / sizeof t[0]; i++) {
		if (adt_get_reg(adt, trace, "reg", t[i].row, &pa, NULL) < 0) {
			tw("TBMON h5: tunables: no reg row %d", t[i].row);
			continue;
		}
		r = tunables_apply_local_addr(path, t[i].prop, (uintptr_t)(pa + t[i].base));
		tw("TBMON h5: tunables %s at 0x%lx: r=%d", t[i].prop, (unsigned long)(pa + t[i].base), r);
	}
	tw("TBMON h5: tunables: rc+0=0x%08x rc+0x2c=0x%08x", (unsigned)t_read32(NULL, (fw_win[port - 2].text + ACIO_RC) + 0), (unsigned)t_read32(NULL, (fw_win[port - 2].text + ACIO_RC) + 0x2c));
}

static void cmd_h5(unsigned port)
{
	struct h5ctx *c = &H5[port - 2];
	uint8_t *d;
	volatile uint32_t *txd, *rxd;
	struct obcm_hdr h = {0, OBCM_SPACE_ROUTER, 0, 0, 1, 0}, rh;
	uint32_t data[OBCM_MAX_DWORDS], hop, w8;
	unsigned long txi, rxi;
	uint32_t derr, i;
	u64 end;
	int n, r;
	const char *stage;
	uint8_t resp[H5_FRAME];

	if (!port_ok(port, "H5") || (reset_run(), !need_state(port, h5_ring0 ? (ST_H3K | ST_H4A | ST_M3UP) : (ST_H3K | ST_H4A | ST_RCFG | ST_H4B), h5_ring0 ? "RING0" : "H5")))
		return;
	if (c->active) {
		tfinal("TBV H5 FAIL stage=state already-set-up (tb off %u first)", port);
		return;
	}
	c->win = fw_win[port - 2].text;
	c->nhi = c->win + ACIO_NHI;
	c->dart = c->win + ACIO_DART;
	hop = t_read32(NULL, c->nhi);
	tw("TBMON h5: nhi=0x%lx hop_count_reg=0x%08x", (unsigned long)c->nhi, (unsigned)hop);
	if (T.fault) {
		tfinal("TBV H5 FAIL stage=ring fault=0x%lx (nhi unreadable)", (unsigned long)T.fault);
		return;
	}
	{ /* M3 mailbox state, read only: inbox ctrl +0x110 (bit16 full), outbox ctrl +0x114 (bit17 empty, bit0 enable) */
		uint64_t mb = 0x2a9108000ULL;

		tw("TBMON h5: m3 mailbox in_ctl=0x%08x out_ctl=0x%08x cpu_ctl+28=0x%08x +44=0x%08x rc+0=0x%08x +0xc=0x%08x +0xa8=0x%08x", (unsigned)t_read32(NULL, mb + 0x110),
		   (unsigned)t_read32(NULL, mb + 0x114), (unsigned)t_read32(NULL, mb - 0x8000 + 0x28), (unsigned)t_read32(NULL, mb - 0x8000 + 0x44),
		   (unsigned)t_read32(NULL, c->win + ACIO_RC), (unsigned)t_read32(NULL, c->win + ACIO_RC + 0xc), (unsigned)t_read32(NULL, c->win + ACIO_RC + 0xa8));
	}
	if (h5_var & 32) { /* M3 run: base-class MXWrap store 0x10 -> CPU-control +0x28 (ACIO class _runCPU(true) has no reconfig function on the M5); plain store, never read-modify-write */
		uint64_t cc = 0x2a9100000ULL;

		unsigned k;

		for (k = 0; k < 8 && !(t_read32(NULL, 0x2a9108000ULL + 0x114) & (1u << 17)); k++) { /* drain the stale outbox first so a fresh HELLO is recognisable */
			uint64_t m0 = read64(0x2a9108000ULL + 0x830), m1 = read64(0x2a9108000ULL + 0x838);

			tw("TBMON h5: drained stale msg%u: %016lx %016lx", k, (unsigned long)m0, (unsigned long)m1);
		}
		tw("TBMON h5: run store +0x28=0x10 (before: +0x44=0x%08x out_ctl=0x%08x)", (unsigned)t_read32(NULL, cc + 0x44), (unsigned)t_read32(NULL, 0x2a9108000ULL + 0x114));
		w32(cc + 0x28, 0x10);
		{
			u64 e2 = get_ticks() + 2 * mrs(CNTFRQ_EL0);

			while (!T.fault && (t_read32(NULL, 0x2a9108000ULL + 0x114) & (1u << 17)) && get_ticks() < e2)
				;
		}
		tw("TBMON h5: after run: +0x44=0x%08x out_ctl=0x%08x in_ctl=0x%08x rc+0xa8=0x%08x", (unsigned)t_read32(NULL, cc + 0x44), (unsigned)t_read32(NULL, 0x2a9108000ULL + 0x114),
		   (unsigned)t_read32(NULL, 0x2a9108000ULL + 0x110), (unsigned)t_read32(NULL, c->win + ACIO_RC + 0xa8));
	}
	if (h5_var & 0x40) { /* orchestrator variant: RUN as bit 4 of +0x44, read-modify-write; wait 2 s for a fresh HELLO */
		uint64_t cc = 0x2a9100000ULL;
		uint32_t b44 = t_read32(NULL, cc + 0x44);
		u64 e2;

		tw("TBMON h5: +0x44 RMW |= 0x10 (before 0x%08x out_ctl=0x%08x)", (unsigned)b44, (unsigned)t_read32(NULL, 0x2a9108000ULL + 0x114));
		w32(cc + 0x44, b44 | 0x10);
		e2 = get_ticks() + 2 * mrs(CNTFRQ_EL0);
		while (!T.fault && (t_read32(NULL, 0x2a9108000ULL + 0x114) & (1u << 17)) && get_ticks() < e2)
			;
		tw("TBMON h5: after +0x44 RMW: +0x44=0x%08x out_ctl=0x%08x", (unsigned)t_read32(NULL, cc + 0x44), (unsigned)t_read32(NULL, 0x2a9108000ULL + 0x114));
	}
	if (h5_var & 0x80) { /* fresh start: rc+0xc = 0, rcfg edge, rc+0xc = 3 (2|LSTX, cable present), poll FW_READY 15 s */
		uint64_t rc = c->win + ACIO_RC;
		uint32_t rv = 0;
		u64 t0 = get_ticks();

		w32(rc + 0xc, 0);
		w32(RECONFIG_REG, 0x4);
		tw("TBMON h5: fresh start: rc+0xc=0 rc+0xa8=0x%08x then rcfg write", (unsigned)t_read32(NULL, rc + 0xa8));
		{
			u64 e3 = get_ticks() + mrs(CNTFRQ_EL0) / 5;

			while (!T.fault && (t_read32(NULL, RECONFIG_REG) & 8) && get_ticks() < e3)
				;
		}
		w32(rc + 0xc, 3);
		while (!T.fault && ((rv = t_read32(NULL, rc + 0xa8)) & RC_FWRDY_MASK) != RC_FWRDY && get_ticks() < t0 + 15 * mrs(CNTFRQ_EL0))
			;
		tw("TBMON h5: fresh start: rc+0xa8=0x%08x rc+0xc=0x%08x out_ctl=0x%08x +0x44=0x%08x after %luus", (unsigned)rv, (unsigned)t_read32(NULL, rc + 0xc),
		   (unsigned)t_read32(NULL, 0x2a9108000ULL + 0x114), (unsigned)t_read32(NULL, c->win + ACIO_CPU_CTL), (unsigned long)((get_ticks() - t0) * 1000000ULL / mrs(CNTFRQ_EL0)));
	}
	if (h5_var & 4) { /* pop what the M3 has queued for the AP (RECV0, then RECV1 pops), at most 8; logged raw */
		unsigned k;

		for (k = 0; k < 8 && !(t_read32(NULL, 0x2a9108000ULL + 0x114) & (1u << 17)); k++) {
			uint64_t m0 = read64(0x2a9108000ULL + 0x830), m1 = read64(0x2a9108000ULL + 0x838);

			tw("TBMON h5: m3 msg%u: %016lx %016lx (ep=%lu type=%lu)", k, (unsigned long)m0, (unsigned long)m1, (unsigned long)(m1 & 0xff), (unsigned long)(m0 >> 52));
		}
		tw("TBMON h5: m3 mailbox out_ctl now 0x%08x", (unsigned)t_read32(NULL, 0x2a9108000ULL + 0x114));
	}
	if (h5_var & 8) { /* minimal RTKit management handshake with the M3 (no endpoint is started, nothing is dereferenced); every message is logged raw */
		char mp[32];
		asc_dev_t *asc;
		struct asc_message m;
		unsigned k, st = 0; /* 0 wait HELLO, 1 epmap, 2 power */
		u64 end;

		snprintf(mp, sizeof mp, "/arm-io/acio-cpu%u", port - 1);
		set_step("rtkit");
		asc = asc_init_at(mp, 0);
		end = get_ticks() + mrs(CNTFRQ_EL0) / 2;
		for (k = 0; asc && k < 24 && get_ticks() < end; k++) {
			unsigned ty;

			if (!asc_recv_timeout(asc, &m, 100000)) {
				if (st == 1) /* epmap done, nothing more queued: now AP power ON */
					break;
				continue;
			}
			ty = (unsigned)((m.msg0 >> 52) & 0xff);
			tw("TBMON h5: m3 rx ep=%u msg=%016lx type=0x%x", (unsigned)m.msg1, (unsigned long)m.msg0, ty);
			if (m.msg1 != 0)
				continue;
			if (ty == 1) { /* HELLO -> ack with the version the M3 offered at most (12) */
				unsigned mx = (unsigned)((m.msg0 >> 16) & 0xffff);
				unsigned v = mx < 12 ? mx : 12;

				m.msg0 = (2ULL << 52) | v | ((u64)v << 16);
				m.msg1 = 0;
				asc_send(asc, &m);
				st = 1;
			} else if (ty == 8) { /* EPMAP -> reply with the same base, DONE or MORE */
				u64 r = (8ULL << 52) | (((m.msg0 >> 32) & 7) << 32);

				r |= (m.msg0 & (1ULL << 51)) ? (1ULL << 51) : 1ULL;
				m.msg0 = r;
				m.msg1 = 0;
				asc_send(asc, &m);
			} else if (ty == 7 && st == 1) {
				break; /* IOP power ack */
			}
		}
		if (asc && (h5_var & 16)) { /* start the application endpoint 0x20 the M3 announced (RTBuddy starts every announced endpoint before the power messages) */
			m.msg0 = (5ULL << 52) | (0x20ULL << 32) | 2;
			m.msg1 = 0;
			asc_send(asc, &m);
			for (k = 0; k < 8 && asc_recv_timeout(asc, &m, 100000); k++)
				tw("TBMON h5: m3 rx1 ep=%u msg=%016lx type=0x%x", (unsigned)m.msg1, (unsigned long)m.msg0, (unsigned)((m.msg0 >> 52) & 0xff));
		}
		if (asc) {
			m.msg0 = (0xbULL << 52) | 0x20; /* AP power ON */
			m.msg1 = 0;
			asc_send(asc, &m);
			for (k = 0; k < 8 && asc_recv_timeout(asc, &m, 100000); k++)
				tw("TBMON h5: m3 rx2 ep=%u msg=%016lx type=0x%x", (unsigned)m.msg1, (unsigned long)m.msg0, (unsigned)((m.msg0 >> 52) & 0xff));
		}
		tw("TBMON h5: rtkit mini done out_ctl=0x%08x in_ctl=0x%08x %luus", (unsigned)t_read32(NULL, 0x2a9108000ULL + 0x114), (unsigned)t_read32(NULL, 0x2a9108000ULL + 0x110), step_us());
	}
	if (h5_var & 1)
		h5_tunables(port);
	/* DMA memory: three table pages and one data page, 16 KiB aligned; DVA == PA (identity) */
	c->active = 1;
	for (i = 0; i < 3; i++) {
		c->tbl[i] = memalign(H5_SZ, H5_SZ);
		if (c->tbl[i])
			memset(c->tbl[i], 0, H5_SZ);
	}
	c->data = memalign(H5_SZ, H5_SZ);
	if (!c->tbl[0] || !c->tbl[1] || !c->tbl[2] || !c->data) {
		tfinal("TBV H5 FAIL stage=dart why=alloc (tb off %u)", port);
		return;
	}
	memset(c->data, 0, H5_SZ);
	c->iova = (uint64_t)c->data;
	tw("TBMON h5: data iova=pa=0x%lx l0=0x%lx l1=0x%lx l2=0x%lx (dart vm window 1 TiB .. 4 TiB)", (unsigned long)c->iova, (unsigned long)c->tbl[0], (unsigned long)c->tbl[1], (unsigned long)c->tbl[2]);
	if ((c->iova >> 40) < 1 || (c->iova >> 42) || ((uint64_t)c->tbl[0] >> 44) || ((uint64_t)c->tbl[1] >> 44) || ((uint64_t)c->tbl[2] >> 44)) {
		tfinal("TBV H5 FAIL stage=dart why=iova-outside-window iova=0x%lx (tb off %u)", (unsigned long)c->iova, port);
		return;
	}
	((uint64_t *)c->tbl[0])[(c->iova >> 36) & 0x7ff] = d_tbl((uint64_t)c->tbl[1]);
	((uint64_t *)c->tbl[1])[(c->iova >> 25) & 0x7ff] = d_tbl((uint64_t)c->tbl[2]);
	((uint64_t *)c->tbl[2])[(c->iova >> 14) & 0x7ff] = d_leaf(c->iova);
	for (i = 0; i < 3; i++)
		dc_civac_range(c->tbl[i], H5_SZ);
	sysop("dsb sy");
	set_step("dart");
	if ((r = dart_sid_on(c->dart, H5_SID_TX, (uint64_t)c->tbl[0], "tx"))) {
		tfinal("TBV H5 FAIL stage=dart sid=0x%x r=%d (tb off %u)", H5_SID_TX, r, port);
		return;
	}
	c->sids |= 1;
	if ((r = dart_sid_on(c->dart, H5_SID_RX, (uint64_t)c->tbl[0], "rx"))) {
		tfinal("TBV H5 FAIL stage=dart sid=0x%x r=%d (tb off %u)", H5_SID_RX, r, port);
		return;
	}
	c->sids |= 2;

	/* descriptors, the request frame and the receive buffers, then one clean of the page */
	d = c->data;
	txd = (volatile uint32_t *)(d + H5_TXD);
	rxd = (volatile uint32_t *)(d + H5_RXD);
	n = obcm_encode_read_req(d + H5_TXB, H5_FRAME, &h);
	if (n != 16) {
		tfinal("TBV H5 FAIL stage=send why=encode r=%d (tb off %u)", n, port);
		return;
	}
	txd[0] = (uint32_t)(c->iova + H5_TXB);
	txd[1] = (uint32_t)((c->iova + H5_TXB) >> 32);
	txd[2] = (uint32_t)n | (1u << 12) | (1u << 16) | (0x4u << 20) | (0x8u << 20); /* length, EOF pdf 1, SOF pdf 1, POSTED | INTERRUPT */
	for (i = 0; i < H5_NRX; i++) {
		uint64_t b = c->iova + H5_RXB + (uint64_t)i * H5_FRAME;

		rxd[4 * i + 0] = (uint32_t)b;
		rxd[4 * i + 1] = (uint32_t)(b >> 32);
		rxd[4 * i + 2] = (0x4u << 20) | (0x8u << 20);
	}
	dc_civac_range(c->data, H5_SZ);
	sysop("dsb sy");
	set_step("ring");
	h5_dump(c, "pre");
	/* RX ring 0, then TX ring 0; interrupts stay off (IRQ_ENABLE untouched) */
	w32(c->nhi + nhi_rx_desc(0) + NHI_DESC_DVA_LO, (uint32_t)(c->iova + H5_RXD));
	w32(c->nhi + nhi_rx_desc(0) + NHI_DESC_DVA_HI, (uint32_t)((c->iova + H5_RXD) >> 32));
	w32(c->nhi + nhi_rx_desc(0) + NHI_DESC_INDEX, 0);
	w32(c->nhi + nhi_rx_desc(0) + NHI_DESC_SIZE, nhi_rx_size_word(H5_NENT, H5_FRAME));
	w32(c->nhi + nhi_rx_ctrl(0) + NHI_CTRL_ALLOC, nhi_rx_ctrl_pdf(0xffff, 0xffff));
	w32(c->nhi + nhi_rx_ctrl(0) + NHI_CTRL_FLAGS, (h5_var & H5V_RAW) ? nhi_rx_ctrl_flags_raw(1) : nhi_rx_ctrl_flags());
	c->rx_on = 1;
	w32(c->nhi + nhi_rx_desc(0) + NHI_DESC_INDEX, H5_NRX); /* consumer index: descriptors 0..3 are the receive buffers */
	w32(c->nhi + nhi_tx_desc(0) + NHI_DESC_DVA_LO, (uint32_t)(c->iova + H5_TXD));
	w32(c->nhi + nhi_tx_desc(0) + NHI_DESC_DVA_HI, (uint32_t)((c->iova + H5_TXD) >> 32));
	w32(c->nhi + nhi_tx_desc(0) + NHI_DESC_INDEX, 0);
	w32(c->nhi + nhi_tx_desc(0) + NHI_DESC_SIZE, H5_NENT);
	w32(c->nhi + nhi_tx_ctrl(0) + NHI_CTRL_ALLOC, nhi_tx_shared_buffer(0, 12));
	w32(c->nhi + nhi_tx_ctrl(0) + NHI_CTRL_FLAGS, nhi_tx_ctrl_flags(!!(h5_var & H5V_RAW), 0, 0, 0, 0)); /* ENABLE; bit 30 raw only with ring0raw */
	c->tx_on = 1;
	if (T.fault) {
		tfinal("TBV H5 FAIL stage=ring fault=0x%lx (tb off %u)", (unsigned long)T.fault, port);
		return;
	}
	if (h5_var & 2) { /* W1C the pending status (the ring bits were already set before anything was queued), then see what comes back */
		w32(c->nhi + NHI_IRQ_STATUS_LO, 0xffffffffu);
		w32(c->nhi + NHI_IRQ_STATUS_HI, 0xffffffffu);
		h5_dump(c, "cleared");
	}
	h5_regs(c, &txi, &rxi, &derr);
	tw("TBMON h5: rings on: tx ctrl=0x%08x idx=0x%08lx, rx ctrl=0x%08x idx=0x%08lx, dart error=0x%08x", (unsigned)t_read32(NULL, c->nhi + nhi_tx_ctrl(0)), txi,
	   (unsigned)t_read32(NULL, c->nhi + nhi_rx_ctrl(0)), rxi, (unsigned)derr);
	/* send: producer index 1 (TX +8 = prod << 16 | cons) */
	w32(c->nhi + nhi_tx_desc(0) + NHI_DESC_INDEX, nhi_tx_index_word(1, 0));
	set_step("send");
	end = get_ticks() + 100000ULL * mrs(CNTFRQ_EL0) / 1000000u;
	do {
		txi = t_read32(NULL, c->nhi + nhi_tx_desc(0) + NHI_DESC_INDEX);
	} while ((txi & 0xffff) != 1 && !T.fault && get_ticks() < end);
	tw("TBMON h5: tx idx=0x%08lx after %luus", txi, step_us());
	if (T.fault || (txi & 0xffff) != 1) {
		h5_regs(c, &txi, &rxi, &derr);
		tfinal("TBV H5 FAIL stage=send tx_idx=0x%08lx rx_idx=0x%08lx dart_err=0x%08x (tb off %u)", txi, rxi, (unsigned)derr, port);
		return;
	}
	/* receive: descriptor 0 gets COMPLETED (bit 21); bounded 1 s */
	set_step("recv");
	end = get_ticks() + mrs(CNTFRQ_EL0);
	do {
		dc_civac_range(c->data + H5_RXD, 16);
		w8 = rxd[2];
	} while (!(w8 & (1u << 21)) && get_ticks() < end);
	h5_dump(c, "post");
	h5_regs(c, &txi, &rxi, &derr);
	tw("TBMON h5: rx desc0 word=0x%08x idx tx=0x%08lx rx=0x%08lx dart_err=0x%08x irq_status=0x%08x after %luus", (unsigned)w8, txi, rxi, (unsigned)derr,
	   (unsigned)t_read32(NULL, c->nhi + NHI_IRQ_STATUS_LO), step_us());
	if (!(w8 & (1u << 21))) {
		tfinal("TBV H5 FAIL stage=recv no-reply desc=0x%08x tx_idx=0x%08lx rx_idx=0x%08lx dart_err=0x%08x (tb off %u)", (unsigned)w8, txi, rxi, (unsigned)derr, port);
		return;
	}
	n = (int)(w8 & 0xfff);
	if (n > (int)H5_FRAME)
		n = (int)H5_FRAME;
	dc_civac_range(c->data + H5_RXB, H5_FRAME);
	memcpy(resp, d + H5_RXB, H5_FRAME);
	tw("TBMON h5: reply len=%d sof=%u eof=%u: %08x %08x %08x %08x", n, (unsigned)((w8 >> 16) & 0xf), (unsigned)((w8 >> 12) & 0xf), (unsigned)__builtin_bswap32(((uint32_t *)resp)[0]),
	   (unsigned)__builtin_bswap32(((uint32_t *)resp)[1]), (unsigned)__builtin_bswap32(((uint32_t *)resp)[2]), (unsigned)__builtin_bswap32(((uint32_t *)resp)[3]));
	r = obcm_decode_read_resp(resp, (size_t)n, &rh, data);
	if (r) {
		stage = r == OBCM_ERR_CRC ? "crc" : "recv";
		tfinal("TBV H5 FAIL stage=%s decode=%d len=%d eof=%u (tb off %u)", stage, r, n, (unsigned)((w8 >> 12) & 0xf), port);
		return;
	}
	tfinal("TBV H5 PASS vid=%04x did=%04x ring0=ok id=%s dw0=0x%08x irq=off (tb off %u undoes it)", (unsigned)(data[0] & 0xffff), (unsigned)(data[0] >> 16),
	       (data[0] & 0xffff) == 0x05ac && (data[0] >> 16) == 0x2012 ? "expected" : "UNEXPECTED", (unsigned)data[0], port);
}

/* tb off, first part: ring stop, descriptor registers cleared, DART streams cleared, memory freed. Returns the number of things that did not go back. */
static unsigned h5_undo(unsigned port)
{
	struct h5ctx *c = &H5[port - 2];
	unsigned bad = 0, i;

	en_valid[port - 2] = 0;
	if (!c->active)
		return 0;
	set_step("h5-off");
	if (c->tx_on) {
		if (nhi_ring_stop(&g_ops, c->nhi, 0, 0))
			bad++;
		w32(c->nhi + nhi_tx_desc(0) + NHI_DESC_DVA_LO, 0);
		w32(c->nhi + nhi_tx_desc(0) + NHI_DESC_DVA_HI, 0);
		w32(c->nhi + nhi_tx_desc(0) + NHI_DESC_SIZE, 0);
		c->tx_on = 0;
	}
	if (c->rx_on) {
		if (nhi_ring_stop(&g_ops, c->nhi, 1, 0))
			bad++;
		w32(c->nhi + nhi_rx_desc(0) + NHI_DESC_DVA_LO, 0);
		w32(c->nhi + nhi_rx_desc(0) + NHI_DESC_DVA_HI, 0);
		w32(c->nhi + nhi_rx_desc(0) + NHI_DESC_SIZE, 0);
		c->rx_on = 0;
	}
	if (c->sids & 1)
		dart_sid_off(c->dart, H5_SID_TX);
	if (c->sids & 2)
		dart_sid_off(c->dart, H5_SID_RX);
	if (T.fault)
		bad++;
	tw("TBMON off: h5 rings stopped, dart streams cleared, bad=%u%s", bad, bad ? " (memory kept: the device may still reach it)" : ", memory freed");
	if (!bad) {
		for (i = 0; i < 3; i++)
			free(c->tbl[i]);
		free(c->data);
		memset(c, 0, sizeof *c);
	}
	return bad;
}

/* ---- tb off ---- */
static void pcie_down(unsigned port); /* tb pcie section */
static void td_down(unsigned port);   /* tb tdart section */
static void dpa_down(unsigned port); /* tb dpaux section */

static void cmd_off(unsigned port)
{
	unsigned i, released = 0, left = 0, bad = 0, h5bad;
	uint32_t ps_cio = 0, v;
	const char *phy = "untouched";
	unsigned ix = port - 2;

	if (!port_ok(port, "OFF"))
		return;
	reset_run();
#ifdef TB_DP_VIDEO
	{ /* the DP video session first (displayRelease, HPD 0, Deactivate, the tunnel use back to 0), before any CM or power teardown */
		char dl[160];

		tbmon_dp_off(port, dl, sizeof dl);
		tw("TBMON off: %s", dl);
	}
#endif
	if (!G.ready) {
		tfinal("TBV OFF PASS port=%u released=0 phy=untouched (nothing was started)", port);
		return;
	}
	dpa_down(port);
	td_down(port); /* TB_DART state before the root port and its DART streams go */
	pcie_down(port);
	if ((bad = h5_undo(port))) /* logged; the power teardown still runs (the ring memory stays allocated) */
		tw("TBMON off: h5 undo failed bad=%u, continuing with the power teardown", bad);
	h5bad = bad;
	bad = 0;
	st_of[ix] = 0;
	if (G.phy_dirty[ix]) { /* a PHY that tb h3 left started: part B of the shutdown touches R39 and PMGR only, safe from any partial state */
		struct tb_phy_cio_cfg cfg;
		struct tb_phy_cio phy_s;
		struct phy_ctx pc;
		uint64_t cpu1;
		uint16_t mx_id;
		uint32_t w[4];
		int r;

		if (phy_cfg(port, &cfg, &cpu1, &mx_id, &pc.mx_ps) || tb_phy_cio_init(&phy_s, &cfg) != TB_OK) {
			tfinal("TBV OFF FAIL port=%u step=phy-cfg", port);
			return;
		}
		pc.port = port;
		cfg.hooks.ctx = &pc;
		cfg.hooks.mxwrap_power = hook_mxwrap;
		cfg.hooks.step = hook_step;
		r = tb_phy_cio_down_partb(&phy_s);
		if (r39_words(&cfg, "off", w, 4) || r || T.fault || tb_phy_cio_probe(&phy_s) != TB_PHY_OFF) {
			tfinal("TBV OFF FAIL port=%u step=%s r=%d r39=0x%x/0x%x (PHY not back in the off state; PMGR domains kept)", port, phy_s.fail_step ? phy_s.fail_step : "state", r, (unsigned)w[0], (unsigned)w[1]);
			return;
		}
		G.phy_dirty[ix] = 0;
		phy = "down";
	}
	set_step_tight("pmgr");
	for (i = G.nown; i-- > 0;) { /* reverse order of the acquisitions */
		const struct pmgr_dev *d;
		int dx;

		if (G.own[i].port != port)
			continue;
		dx = dev_ix(G.own[i].id);
		d = &G.devs[dx];
		if (pmgr_release(G.pm, G.own[i].id, PMGR_RUN) != TB_OK) {
			tw("TBMON off: release %s failed", dev_name(G.own[i].id));
			bad++;
			continue;
		}
		released++;
		G.dev_held[dx] = 1;
		G.own[i].port = 0; /* released */
		if (!(d->flags & PMGR_DEVF_NO_PS) && !tbmon_glue_rd32(d->ps_addr, &v)) {
			int stays = (d->flags & PMGR_DEVF_CRITICAL) != 0;

			tw("TBMON off: %s ps=0x%08x %s", dev_name(d->id), (unsigned)v, stays ? "left on (was on before)" : "released");
		}
	}
	for (i = 0; i < G.nown; i++) { /* compact */
		if (G.own[i].port)
			G.own[left++] = G.own[i];
	}
	G.nown = left;
	/* any domain this boot acquired that nothing holds any more and that was off at the start must read off again; a still-referenced one (the other port's) is skipped */
	for (i = 0; i < G.ndevs; i++) {
		const struct pmgr_dev *d = &G.devs[i];

		if ((d->flags & (PMGR_DEVF_NO_PS | PMGR_DEVF_CRITICAL)) || !G.dev_held[i] || pmgr_level(G.pm, d->id) != 0)
			continue; /* a domain no verb of this boot turned on (read neither on nor off at init, e.g. the dpaux gate) is left as it was */
		if (!tbmon_glue_rd32(d->ps_addr, &v) && !PS_OFF(v)) {
			tw("TBMON off: %s ps=0x%08x NOT off", dev_name(d->id), (unsigned)v);
			bad++;
		}
	}
	if (!tbmon_glue_rd32(port == 2 ? 0x280600290ULL : 0x2806002e8ULL, &ps_cio))
		ps_cio &= 0x3ffu;
	if (bad || T.fault)
		tfinal("TBV OFF FAIL port=%u released=%u phy=%s bad=%u ps_cio=0x%03x h5bad=%u", port, released, phy, bad, (unsigned)ps_cio, h5bad);
	else
		tfinal("TBV OFF %s port=%u released=%u phy=%s ps_cio=0x%03x pmgr_nonfatal=%u h5bad=%u", h5bad ? "PASS(power; h5 undo failed)" : "PASS", port, released, phy, (unsigned)ps_cio, pmgr_nonfatal_timeouts(G.pm), h5bad);
}

/* ---- tb m3up / tb m3dump / tb ring0: START-SEQUENCE steps 0-15 (private doc tb5-re/START-SEQUENCE.md). Volatile writes only. ----
 * "tb m3up <port> [skipmask]": bit n of skipmask (hex) skips step n (3..11); each step is its own function and logs
 * register values before and after plus elapsed us. A step that fails ends the run with a verdict naming the stage. */
#define M3_MB 0x2a9108000ULL
#define M3_CC 0x2a9100000ULL
#define M3_PS_CIO 0x280600290ULL
static unsigned arg_mask; /* optional hex argument after the port */
static struct {
	uint64_t rc;
	u64 t0;
	int fail;
	const char *stage;
} M3;

static unsigned long m3_us(void)
{
	return (unsigned long)ticks_to_usecs(get_ticks() - M3.t0);
}

static void m3_snap(const char *tag)
{
	tw("TBMON m3up %s: rc+0c=0x%08x rc+a8=0x%08x C+28=0x%08x C+44=0x%08x M+110=0x%08x M+114=0x%08x t=%luus", tag, (unsigned)t_read32(NULL, M3.rc + 0xc), (unsigned)t_read32(NULL, M3.rc + 0xa8),
	   (unsigned)t_read32(NULL, M3_CC + 0x28), (unsigned)t_read32(NULL, M3_CC + 0x44), (unsigned)t_read32(NULL, M3_MB + 0x110), (unsigned)t_read32(NULL, M3_MB + 0x114), m3_us());
}

static int m3_empty(void)
{
	return !!(t_read32(NULL, M3_MB + 0x114) & (1u << 17));
}

static void m3_pop(uint64_t *m0, uint64_t *m1)
{
	*m0 = read64(M3_MB + 0x830);
	*m1 = read64(M3_MB + 0x838);
}

static void m3_send(uint64_t m0, uint64_t m1)
{
	write64(M3_MB + 0x800, m0);
	write64(M3_MB + 0x808, m1);
}

/* wait until the outbox is non-empty or timeout; 0 = message there */
static int m3_wait_msg(uint32_t us)
{
	u64 end = get_ticks() + (u64)us * mrs(CNTFRQ_EL0) / 1000000u + 1;

	while (!T.fault && m3_empty())
		if (get_ticks() >= end)
			return -1;
	return T.fault ? -1 : 0;
}

static void m3_s0(void)
{
	set_step("s0");
	tw("TBMON m3up s0 snapshot: PS_ATC1_CIO=0x%08x", (unsigned)t_read32(NULL, M3_PS_CIO));
	m3_snap("s0");
}

static void m3_s12(unsigned ix, unsigned mask)
{
	set_step("s12");
	tw("TBMON m3up s1 h3k state=%s, s2 h4a state=%s (run earlier as separate verbs)", (st_of[ix] & ST_H3K) ? "done" : "MISSING", (st_of[ix] & ST_H4A) ? "done" : "MISSING");
	(void)mask;
}

static void m3_s3(void)
{
	unsigned k;

	set_step("s3");
	for (k = 0; k < 16 && !T.fault && !m3_empty(); k++) {
		uint64_t a, b;

		m3_pop(&a, &b);
		tw("TBMON m3up s3 drained%u: %016lx %016lx", k, (unsigned long)a, (unsigned long)b);
	}
	m3_snap("s3-after");
	if (!m3_empty()) {
		M3.fail = 1;
		M3.stage = "drain";
	}
}

static int m3_pre_edge; /* 1 = no reconfig edge yet on this boot: the M3 block SErrors, no snapshot */

static void m3_s4(void)
{
	set_step("s4");
	if (!m3_pre_edge)
		m3_snap("s4-before");
	if (t_poll32(NULL, RECONFIG_REG, 0x8, 0, 200000)) {
		M3.fail = 1;
		M3.stage = "edge-idle";
		return;
	}
	t_write32(NULL, RECONFIG_REG, 0x4);
	if (T.fault || t_poll32(NULL, RECONFIG_REG, 0x8, 0, 200000)) {
		M3.fail = 1;
		M3.stage = "edge-done";
		return;
	}
	tw("TBMON m3up s4 edge done us=%lu", step_us());
	m3_snap("s4-after");
}

static void m3_s5(void)
{
	uint64_t a, b;

	set_step("s5");
	if (m3_wait_msg(100000)) {
		tw("TBMON m3up s5: no fresh HELLO at 100ms (%luus)", step_us());
		m3_snap("s5-100ms");
		if (m3_wait_msg(900000)) {
			tw("TBMON m3up s5: no fresh HELLO at 1s (%luus)", step_us());
			m3_snap("s5-1s");
			M3.fail = 1;
			M3.stage = "no-fresh-hello";
			return;
		}
	}
	m3_pop(&a, &b);
	tw("TBMON m3up s5 FRESH HELLO after %luus: %016lx %016lx (ep=%lu type=%lu min=0x%lx max=0x%lx)", step_us(), (unsigned long)a, (unsigned long)b, (unsigned long)(b & 0xff), (unsigned long)(a >> 52),
	   (unsigned long)(a & 0xffff), (unsigned long)((a >> 16) & 0xffff));
	if ((a >> 52) != 1 || (b & 0xff)) {
		M3.fail = 1;
		M3.stage = "hello-format";
	}
}

static void m3_s6(void)
{
	set_step("s6");
	m3_send(0x00200000000c000cULL, 0); /* 0x0020_0000_000c_000c */
	tw("TBMON m3up s6 HELLO-ack sent 0020_0000_000c_000c");
	m3_snap("s6-after");
}

static void m3_s7(void)
{
	unsigned k;

	set_step("s7");
	for (k = 0; k < 8; k++) {
		uint64_t a, b, r;

		if (m3_wait_msg(100000)) {
			tw("TBMON m3up s7: no further message (k=%u)", k);
			M3.fail = 1;
			M3.stage = "epmap-timeout";
			return;
		}
		m3_pop(&a, &b);
		tw("TBMON m3up s7 rx%u: %016lx %016lx type=%lu", k, (unsigned long)a, (unsigned long)b, (unsigned long)(a >> 52));
		if ((a >> 52) != 8) {
			M3.fail = 1;
			M3.stage = "epmap-unexpected";
			return;
		}
		r = (8ULL << 52) | (a & ((1ULL << 51) | (0x3fULL << 32))) | (((a >> 32) & 0x3f) == 0 ? 1 : 0);
		m3_send(r, 0);
		tw("TBMON m3up s7 tx%u: %016lx", k, (unsigned long)r);
		if (a & (1ULL << 51))
			break;
	}
	{
		u64 end = get_ticks() + mrs(CNTFRQ_EL0) / 10;

		while (!T.fault && !(t_read32(NULL, M3_MB + 0x110) & (1u << 17)) && get_ticks() < end)
			;
	}
	m3_snap("s7-after");
	if (!(t_read32(NULL, M3_MB + 0x110) & (1u << 17))) {
		M3.fail = 1;
		M3.stage = "inbox-not-drained";
	}
}

/* ---- the M3's RTKit syslog endpoint (2), m3fast flag 0x400; read with `tb m3log` ----
 * RTKit syslog protocol (public: Linux drivers/soc/apple/rtkit.c): type 8 = init (bits 7:0 entries, bits 47:24 text size), type 1 =
 * buffer request (bits 51:44 4 KiB pages, bits 43:0 IOP address: a non-zero address is the IOP's own buffer, which the AP maps and
 * does not answer, as RTBuddySyslogEndpoint::_handleRequestSyslogBuffer does), type 5 = one line (bits 7:0 entry index: the AP copies
 * the entry, then echoes the message to free it; the IOP waits for that when its ring is full). Entry = 0x20 + text size bytes:
 * flags, 0, 24-byte context ("file:line"), text. The IOP address is translated with the nub's ADT segment-ranges (32-byte records:
 * PA, IOP address, -, size in the low word); the buffer is read only inside a record. Lines are kept here (SL_NL) and printed by
 * `tb m3log`; the outbox is pumped at every tb verb and in the ring-0 waits while the endpoint is on. */
#define M3_EP_SYSLOG 2u
#define SL_NL 96u
#define SL_LL 128u
static struct {
	int on, mapped;
	unsigned n, sz, pages, acks, lines, shown, notmapped;
	uint64_t iova, pa;
	char l[SL_NL][SL_LL];
} SL;

static void __attribute__((format(printf, 1, 2))) sl_note(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(SL.l[SL.lines % SL_NL], SL_LL, fmt, ap);
	va_end(ap);
	SL.lines++;
}

static void sl_map(unsigned port)
{
	char path[48];
	int off;
	u32 len = 0;
	const uint8_t *p;
	uint64_t size = (uint64_t)SL.pages << 12;
	unsigned i;

	SL.mapped = 0;
	snprintf(path, sizeof path, "/arm-io/acio-cpu%u/iop-acio%u-nub", port - 1, port - 1);
	off = adt_path_offset(adt, path);
	p = off < 0 ? NULL : adt_getprop(adt, off, "segment-ranges", &len);
	for (i = 0; p && i + 32 <= len; i += 32) {
		uint64_t pa, iop, rs;

		memcpy(&pa, p + i, 8);
		memcpy(&iop, p + i + 8, 8);
		memcpy(&rs, p + i + 24, 8);
		rs &= 0xffffffffu;
		if (SL.iova >= iop && size && SL.iova - iop <= rs && size <= rs - (SL.iova - iop)) {
			SL.pa = pa + (SL.iova - iop);
			SL.mapped = 1;
			break;
		}
	}
	sl_note("syslog buffer iova=0x%lx size=0x%lx %s pa=0x%lx", (unsigned long)SL.iova, (unsigned long)size, SL.mapped ? "mapped" : p ? "OUTSIDE segment-ranges" : "no segment-ranges",
		(unsigned long)SL.pa);
}

static void sl_str(uint64_t a, unsigned max, char *b)
{
	unsigned i, k = 0;

	for (i = 0; i < max && !T.fault; i += 4) {
		uint32_t w = t_read32(NULL, a + i);
		unsigned j;

		for (j = 0; j < 4 && i + j < max; j++) {
			unsigned c = (w >> (8 * j)) & 0xffu;

			if (!c) {
				b[k] = 0;
				return;
			}
			b[k++] = c >= 0x20 && c < 0x7f ? (char)c : '.';
		}
	}
	b[k] = 0;
}

static void sl_entry(unsigned idx)
{
	uint64_t es = 0x20u + (uint64_t)SL.sz, e;
	char ctx[28], txt[100];

	if (!SL.mapped || !SL.n || idx >= SL.n || (uint64_t)(idx + 1) * es > ((uint64_t)SL.pages << 12)) {
		SL.notmapped++;
		sl_note("[%u] (entry not readable: mapped=%d entries=%u size=%u)", idx, SL.mapped, SL.n, SL.sz);
		return;
	}
	e = SL.pa + idx * es;
	sl_str(e + 8, 24, ctx);
	sl_str(e + 0x20, SL.sz < sizeof txt - 1 ? SL.sz : (unsigned)sizeof txt - 1, txt);
	sl_note("%s %s", ctx, txt);
}

static void sl_rx(unsigned port, uint64_t m)
{
	unsigned ty = (unsigned)(m >> 52) & 0xfu;

	if (ty == 8) {
		SL.n = (unsigned)(m & 0xffu);
		SL.sz = (unsigned)((m >> 24) & 0xffffffu);
		if (SL.sz > 0x400u)
			SL.sz = 0;
		sl_note("syslog init %016lx entries=%u size=%u", (unsigned long)m, SL.n, SL.sz);
	} else if (ty == 1) {
		SL.pages = (unsigned)((m >> 44) & 0xffu);
		SL.iova = m & ((1ULL << 44) - 1);
		sl_note("syslog buffer request %016lx", (unsigned long)m);
		if (SL.iova)
			sl_map(port);
		else
			sl_note("syslog wants an AP buffer (address 0): none given");
	} else if (ty == 5) {
		sl_entry((unsigned)(m & 0xffu));
		m3_send(m, M3_EP_SYSLOG);
		SL.acks++;
	} else {
		sl_note("syslog rx %016lx type=%u", (unsigned long)m, ty);
	}
}

/* everything in the M3 outbox: syslog messages handled, anything else noted */
static void sl_pump(void)
{
	unsigned k;

	if (!SL.on)
		return;
	for (k = 0; k < 64 && !T.fault && !m3_empty(); k++) {
		uint64_t a, b;

		m3_pop(&a, &b);
		if ((b & 0xffu) == M3_EP_SYSLOG)
			sl_rx(2, a);
		else
			sl_note("m3 rx ep=%u %016lx type=0x%lx", (unsigned)(b & 0xffu), (unsigned long)a, (unsigned long)((a >> 52) & 0xfu));
	}
}

/* wait (ceiling `us`) for an outbox message of RTKit type `ty` on endpoint `ep` (msg1 bits 0..7), logging every message
 * popped; the changes of C+0x44 (M3 run/idle bit1) are counted and the first 16 printed; 1 = seen, *m0 = the message */
static int m3_wait_ep(unsigned ep, unsigned ty, uint32_t us, const char *tag, uint64_t *m0)
{
	u64 end = get_ticks() + (u64)us * mrs(CNTFRQ_EL0) / 1000000u + 1;
	uint32_t c44 = t_read32(NULL, M3_CC + 0x44), ct[16];
	unsigned nc = 0, tot = 0, i;
	int seen = 0;

	while (!T.fault && get_ticks() < end) {
		uint64_t a, b;
		uint32_t c = t_read32(NULL, M3_CC + 0x44);

		if (c != c44) {
			if (nc < 16)
				ct[nc++] = (uint32_t)m3_us() << 1 | (c & 2u ? 1u : 0u);
			tot++;
		}
		c44 = c;
		if (m3_empty())
			continue;
		m3_pop(&a, &b);
		if (SL.on && (b & 0xff) == M3_EP_SYSLOG && ep != M3_EP_SYSLOG) { /* syslog traffic meanwhile: handled, not the awaited message */
			sl_rx(2, a);
			continue;
		}
		tw("TBMON m3up %s rx: %016lx %016lx ep=%u type=0x%lx t=%luus", tag, (unsigned long)a, (unsigned long)b, (unsigned)(b & 0xff), (unsigned long)((a >> 52) & 0xf), m3_us());
		if ((b & 0xff) == ep && ((a >> 52) & 0xf) == ty) {
			*m0 = a;
			seen = 1;
			break;
		}
	}
	if (tot) {
		char b[160];
		unsigned n = 0;

		for (i = 0; i < nc; i++)
			n += (unsigned)snprintf(b + n, sizeof b - n, " %u%c", (unsigned)(ct[i] >> 1), ct[i] & 1u ? 'i' : 'r');
		tw("TBMON m3up %s C+44 changes=%u:%s", tag, tot, b);
	}
	return seen;
}

/* s7b (m3fast flag 512): the rest of the RTKit cold boot after the roll call, in m1n1/RTBuddy order (HW tb5-deep-5..8,
 * analysis in the private notes). After the roll call the M3 runs its boot power transition, and that transition does not
 * finish (no IOP power ack) until the AP has started the crashlog endpoint (1, announced in the roll call) and answered
 * its buffer request; the M3 waits for both without a time limit. The answer "address 0" (no crash buffer) is accepted.
 * Then the M3 sends its power ack (type 7, 0x20), the AP announces its own power state ON once (0x00b0000000000020) and
 * the M3 answers with type 0xb: from then on the firmware reports itself ready. The AP power message is sent once and
 * only after the type 7: a repeated one is fatal to the firmware. Ceilings: 0.5 s for the buffer request, 1.5 s for each
 * power ack (well above what tb5-deep-6..8 measured, under 10 ms each). */
#define M3_EP_CRASHLOG 1u

static void m3_s7b(void)
{
	uint64_t a = 0, rep;

	set_step("s7b");
	m3_send((5ULL << 52) | ((uint64_t)M3_EP_CRASHLOG << 32) | 2u, 0);
	tw("TBMON m3up s7b tx STARTEP ep=%u %016lx t=%luus", M3_EP_CRASHLOG, (unsigned long)((5ULL << 52) | ((uint64_t)M3_EP_CRASHLOG << 32) | 2u), m3_us());
	if (SL.on) { /* m3fast flag 0x400: the syslog endpoint too, before the boot power transition runs its callbacks */
		m3_send((5ULL << 52) | ((uint64_t)M3_EP_SYSLOG << 32) | 2u, 0);
		tw("TBMON m3up s7b tx STARTEP ep=%u (syslog) t=%luus", M3_EP_SYSLOG, m3_us());
	}
	if (!m3_wait_ep(M3_EP_CRASHLOG, 1, 500000, "s7b-crash", &a)) {
		m3_snap("s7b-no-bufreq");
		M3.fail = 1;
		M3.stage = "crashlog-bufreq";
		return;
	}
	rep = (1ULL << 52) | (a & (0xffULL << 44)); /* type 1, the page count asked for, address 0 */
	m3_send(rep, M3_EP_CRASHLOG);
	tw("TBMON m3up s7b tx crash buffer reply ep=%u %016lx (address 0: no crash buffer) t=%luus", M3_EP_CRASHLOG, (unsigned long)rep, m3_us());
	if (!m3_wait_ep(0, 7, 1500000, "s7b-iop", &a)) {
		m3_snap("s7b-no-iop-ack");
		M3.fail = 1;
		M3.stage = "iop-power-ack";
		return;
	}
	m3_send(0x00b0000000000020ULL, 0);
	tw("TBMON m3up s7b tx AP power ON 00b0000000000020 t=%luus", m3_us());
	if (!m3_wait_ep(0, 0xb, 1500000, "s7b-ap", &a)) {
		M3.fail = 1;
		M3.stage = "ap-power-ack";
	}
	m3_snap("s7b-after");
}

static void m3_s8(void)
{
	set_step("s8");
	tw("TBMON m3up s8 send nothing more; s9 no sleep");
	m3_snap("s8");
}

static void m3_s10(void)
{
	set_step("s10");
	m3_snap("s10-before");
	t_write32(NULL, M3.rc + 0xc, 3); /* cable value; the LSTX GPIO is not driven (gap) */
	m3_snap("s10-after");
}

static void m3_s11(void)
{
	set_step("s11");
	if (t_poll32(NULL, M3.rc + 0xa8, RC_FWRDY_MASK, RC_FWRDY, 1000000)) {
		M3.fail = 1;
		M3.stage = "fw-ready";
	}
	tw("TBMON m3up s11 rc+a8=0x%08x bit31=%u us=%lu", (unsigned)t_read32(NULL, M3.rc + 0xa8), (unsigned)(t_read32(NULL, M3.rc + 0xa8) >> 31), step_us());
	m3_snap("s11-after");
}

static void cmd_m3up(unsigned port)
{
	unsigned ix = port - 2, mk = arg_mask;
	uint64_t win;

	if (!port_ok(port, "M3UP") || (reset_run(), !need_state(port, ST_H3K | ST_H4A, "M3UP")))
		return;
	win = fw_win[ix].text;
	M3.rc = win + ACIO_RC;
	M3.t0 = get_ticks();
	M3.fail = 0;
	M3.stage = "";
	tw("TBMON m3up: port=%u skipmask=0x%x", port, mk);
	m3_s12(ix, mk);
	if (!(st_of[ix] & ST_RCFG)) { /* HW run a1: the mailbox/CPU block SErrors before the first reconfig edge, so a drain cannot come first; edge 1 here, then the real sequence */
		tw("TBMON m3up: no reconfig edge yet on this boot (the M3 block is not accessible before it): edge 1 first");
		m3_pre_edge = 1;
		m3_s4();
		m3_pre_edge = 0;
		if (M3.fail || T.fault) {
			tfinal("TBV M3UP FAIL stage=pre-%s", M3.stage);
			return;
		}
		st_of[ix] |= ST_RCFG;
	}
	m3_s0();
#define M3STEP(n, f) \
	if (!M3.fail && !T.fault && !(mk & (1u << (n)))) \
		f; \
	else if (mk & (1u << (n))) \
		tw("TBMON m3up s%d skipped", n)
	M3STEP(3, m3_s3());
	M3STEP(4, m3_s4());
	M3STEP(5, m3_s5());
	M3STEP(6, m3_s6());
	M3STEP(7, m3_s7());
	M3STEP(8, m3_s8());
	M3STEP(10, m3_s10());
	M3STEP(11, m3_s11());
#undef M3STEP
	if (T.fault) {
		tfinal("TBV M3UP FAIL stage=fault fault=0x%lx (tb off %u)", (unsigned long)T.fault, port);
		return;
	}
	if (M3.fail) {
		tfinal("TBV M3UP FAIL stage=%s us=%lu (tb off %u)", M3.stage, m3_us(), port);
		return;
	}
	st_of[ix] |= ST_M3UP;
	tfinal("TBV M3UP PASS mask=0x%x fwready=0x%08x us=%lu", mk, (unsigned)t_read32(NULL, M3.rc + 0xa8), m3_us());
}

/* tb m3fast <port> [flags]: edge, then HELLO popped and the ack written back to back (w4 hypothesis: the M3 boot-handshake loop times out
 * when the ack comes in a later verb; macOS acks in the same ms). flags: 1 = reserved (patchbay: not needed),
 * 2 = also s10/s11 after EPMAP, 4 = dump C+0x100..0x11c, rc+0xa8 and the SRAM marker after the ack,
 * 512 = s7b after the roll call: start the crashlog endpoint, answer its buffer request (no buffer), wait for the M3 power
 * ack (type 7), then AP power ON once and wait for the type 0xb answer. */
static void cmd_m3fast(unsigned port)
{
	unsigned ix = port - 2, fl = arg_mask;
	uint64_t a, b, win, t_hello, t_ack;
	u64 end, t_early = 0;

	if (!port_ok(port, "M3FAST") || (reset_run(), !need_state(port, (fl & 64) ? ST_H3K : (ST_H3K | ST_H4A), "M3FAST")))
		return;
	if (fl & 64) { /* hypothesis 4: the M3 starts at domain power-on and its handshake wait runs out (~70 ms): power the domains and edge/ack in one verb */
		h4a_chain = 1;
		O.quiet = 1;
		cmd_h4a(port, 0);
		O.quiet = 0;
		h4a_chain = 0;
		if (T.fault || !(st_of[ix] & ST_H4A)) {
			tfinal("TBV M3FAST FAIL stage=chained-h4a fault=0x%lx", (unsigned long)T.fault);
			return;
		}
		reset_run();
	}
	win = fw_win[ix].text;
	M3.rc = win + ACIO_RC;
	M3.t0 = get_ticks();
	M3.fail = 0;
	M3.stage = "";
	memset(&SL, 0, sizeof SL);
	SL.on = (fl & 0x400) && (fl & 512) && port == 2; /* the mailbox address here is port 2's */
	tw("TBMON m3fast: port=%u flags=0x%x rcfg_done=%d", port, fl, !!(st_of[ix] & ST_RCFG));
	if (fl & 8) { /* hypothesis 2: the HELLO is posted early in the 6-17 ms edge; poll the mailbox while bit3 is still set (may SError) */
		u64 e2;

		set_step("fast-edge");
		if (t_poll32(NULL, RECONFIG_REG, 0x8, 0, 200000)) {
			tfinal("TBV M3FAST FAIL stage=edge-idle");
			return;
		}
		t_write32(NULL, RECONFIG_REG, 0x4);
		t_early = get_ticks();
		e2 = t_early + mrs(CNTFRQ_EL0) / 5;
		while (!T.fault && get_ticks() < e2) {
			if (!m3_empty())
				break;
		}
		tw("TBMON m3fast early poll: HELLO after %lu ns (reconfig=0x%08x)", (unsigned long)(get_ticks() - t_early), (unsigned)t_read32(NULL, RECONFIG_REG));
		st_of[ix] |= ST_RCFG;
		goto have_edge;
	}
	m3_pre_edge = !(st_of[ix] & ST_RCFG);
	m3_s4();
	m3_pre_edge = 0;
	if (M3.fail || T.fault) {
		tfinal("TBV M3FAST FAIL stage=%s fault=0x%lx", M3.stage, (unsigned long)T.fault);
		return;
	}
	st_of[ix] |= ST_RCFG;
have_edge:
	if (fl & 16) { /* hypothesis 3: the HELLO seen at the edge is stale (outbox retained); watch 150 ms for a fresh one, change log only */
		struct { u64 t; uint32_t o, c, k, mk; } ev[24];
		unsigned n = 0, i;
		uint32_t lo = ~0u, lc = ~0u, lk = ~0u, lm = ~0u;
		u64 t0 = get_ticks(), te = t0 + mrs(CNTFRQ_EL0) * 15 / 100;

		while (!T.fault && get_ticks() < te && n < 24) {
			uint32_t o = t_read32(NULL, M3_MB + 0x114), c = t_read32(NULL, M3_CC + 0x44), k = t_read32(NULL, M3_CC + 0x104), mk = t_read32(NULL, 0x2a9082294ULL);

			if (o != lo || c != lc || k != lk || mk != lm) {
				ev[n].t = get_ticks() - t0; ev[n].o = o; ev[n].c = c; ev[n].k = k; ev[n].mk = mk; n++;
				lo = o; lc = c; lk = k; lm = mk;
			}
		}
		for (i = 0; i < n; i++)
			tw("TBMON m3fast watch +%luus: M+114=0x%08x C+44=0x%08x C+104=0x%08x marker=0x%08x", (unsigned long)(ev[i].t / 1000), (unsigned)ev[i].o, (unsigned)ev[i].c, (unsigned)ev[i].k, (unsigned)ev[i].mk);
		tw("TBMON m3fast watch: %u changes in 150 ms", n);
	}
	end = get_ticks() + mrs(CNTFRQ_EL0) / 10;
	while (!T.fault && m3_empty())
		if (get_ticks() >= end)
			break;
	if (T.fault || m3_empty()) {
		m3_snap("fast-nohello");
		tfinal("TBV M3FAST FAIL stage=no-hello fault=0x%lx", (unsigned long)T.fault);
		return;
	}
	t_hello = get_ticks();
	m3_pop(&a, &b);
	if (fl & 128) { /* hypothesis 5: LSTX pin to function 1 (w3-lstx-wake-data.md: (v & ~0x270) | 0x210, refused when bit21 is set), before the ack */
		uint32_t v = t_read32(NULL, 0x29082413cULL);

		tw("TBMON m3fast LSTX pin before=0x%08x", (unsigned)v);
		if (!(v & (1u << 21))) {
			tbmon_glue_wr32(0x29082413cULL, (v & ~0x270u) | 0x210u);
			tw("TBMON m3fast LSTX pin after=0x%08x", (unsigned)t_read32(NULL, 0x29082413cULL));
		}
	}
	/* flag 1 (patchbay) is not implemented: w4-patchbay RE shows the live values equal macOS and the fields are unaligned (no u8 glue write) */
	m3_send(0x00200000000c000cULL, 0);
	t_ack = get_ticks();
	tw("TBMON m3fast HELLO %016lx %016lx; ack sent %lu ticks after the HELLO was seen (cntfrq %lu) t=%luus", (unsigned long)a, (unsigned long)b, (unsigned long)(t_ack - t_hello), (unsigned long)mrs(CNTFRQ_EL0), m3_us());
	m3_snap("fast-ack");
	if (fl & 4)
		tw("TBMON m3fast C+104=0x%08x C+108=0x%08x C+10c=0x%08x marker=0x%08x", (unsigned)t_read32(NULL, M3_CC + 0x104), (unsigned)t_read32(NULL, M3_CC + 0x108), (unsigned)t_read32(NULL, M3_CC + 0x10c), (unsigned)t_read32(NULL, 0x2a9082294ULL));
	if (fl & 32) { /* watch inbox/outbox/idle/C+104 for 150 ms after the ack */
		struct { u64 t; uint32_t i, o, c, k; } ev[24];
		unsigned n = 0, i;
		uint32_t li = ~0u, lo = ~0u, lc = ~0u, lk = ~0u;
		u64 t0 = get_ticks(), te = t0 + mrs(CNTFRQ_EL0) * 15 / 100;

		while (!T.fault && get_ticks() < te && n < 24) {
			uint32_t in = t_read32(NULL, M3_MB + 0x110), o = t_read32(NULL, M3_MB + 0x114), c = t_read32(NULL, M3_CC + 0x44), k = t_read32(NULL, M3_CC + 0x104);

			if (in != li || o != lo || c != lc || k != lk) {
				ev[n].t = get_ticks() - t0; ev[n].i = in; ev[n].o = o; ev[n].c = c; ev[n].k = k; n++;
				li = in; lo = o; lc = c; lk = k;
			}
		}
		for (i = 0; i < n; i++)
			tw("TBMON m3fast postack +%luus: M+110=0x%08x M+114=0x%08x C+44=0x%08x C+104=0x%08x", (unsigned long)(ev[i].t / 1000), (unsigned)ev[i].i, (unsigned)ev[i].o, (unsigned)ev[i].c, (unsigned)ev[i].k);
	}
	if (fl & 256) { /* w5 quick test: RTKit management messages one at a time, watch the outbox 200 ms after each */
		static const uint64_t qm[3] = { 0x0060000000000220ULL, 0x00b0000000000020ULL, 0x00200000000c000cULL };
		unsigned q, n;

		for (q = 0; q < 3 && !T.fault; q++) {
			u64 qe;

			m3_send(qm[q], 0);
			qe = get_ticks() + mrs(CNTFRQ_EL0) / 5;
			n = 0;
			while (!T.fault && get_ticks() < qe) {
				if (!m3_empty()) {
					uint64_t qa, qb;

					m3_pop(&qa, &qb);
					tw("TBMON m3fast Q%u rx: %016lx %016lx", q + 1, (unsigned long)qa, (unsigned long)qb);
					if (++n >= 4)
						break;
				}
			}
			tw("TBMON m3fast Q%u tx=%016lx rx=%u M+110=0x%08x M+114=0x%08x C+44=0x%08x C+104=0x%08x rc+a8=0x%08x", q + 1, (unsigned long)qm[q], n, (unsigned)t_read32(NULL, M3_MB + 0x110),
			   (unsigned)t_read32(NULL, M3_MB + 0x114), (unsigned)t_read32(NULL, M3_CC + 0x44), (unsigned)t_read32(NULL, M3_CC + 0x104), (unsigned)t_read32(NULL, M3.rc + 0xa8));
		}
		tfinal("TBV M3FAST QUICK done (see Q lines)");
		return;
	}
	m3_s7();
	if (!M3.fail && (fl & 512))
		m3_s7b();
	if (SL.on && !M3.fail && !T.fault) { /* the firmware's first lines: until its ready line, ceiling 300 ms */
		u64 e3 = get_ticks() + mrs(CNTFRQ_EL0) * 3 / 10;
		unsigned i, rdy = 0;

		while (!T.fault && !rdy && get_ticks() < e3) {
			unsigned l0 = SL.lines;

			sl_pump();
			for (i = l0; i < SL.lines && !rdy; i++)
				rdy = !!strstr(SL.l[i % SL_NL], "READY");
		}
		tw("TBMON m3fast syslog: lines=%u acks=%u entries=%u size=%u iova=0x%lx mapped=%d ready_line=%u t=%luus", SL.lines, SL.acks, SL.n, SL.sz, (unsigned long)SL.iova, SL.mapped, rdy, m3_us());
	}
	if (!M3.fail && (fl & 2)) {
		m3_s10();
		m3_s11();
	}
	if (fl & 4)
		tw("TBMON m3fast after: C+104=0x%08x rc+a8=0x%08x marker=0x%08x", (unsigned)t_read32(NULL, M3_CC + 0x104), (unsigned)t_read32(NULL, M3.rc + 0xa8), (unsigned)t_read32(NULL, 0x2a9082294ULL));
	if (T.fault || M3.fail) {
		tfinal("TBV M3FAST FAIL stage=%s fault=0x%lx us=%lu (tb off %u)", M3.stage, (unsigned long)T.fault, m3_us(), port);
		return;
	}
	st_of[ix] |= ST_M3UP;
	tfinal("TBV M3FAST PASS flags=0x%x us=%lu", fl, m3_us());
}

static void dump_range(const char *tag, uint64_t base, unsigned from, unsigned to, unsigned skip_lo, unsigned skip_hi)
{
	unsigned o, k;

	for (o = from; o < to && !T.fault; o += 32) {
		char b[160];
		unsigned n = 0;

		n += (unsigned)snprintf(b + n, sizeof b - n, "TBMON m3dump %s+%03x:", tag, o);
		for (k = 0; k < 32; k += 4) {
			if (o + k >= skip_lo && o + k < skip_hi)
				n += (unsigned)snprintf(b + n, sizeof b - n, " --------");
			else
				n += (unsigned)snprintf(b + n, sizeof b - n, " %08x", (unsigned)t_read32(NULL, base + o + k));
		}
		tw("%s", b);
	}
}

static void cmd_m3dump(unsigned port)
{
	unsigned sel = arg_mask ? arg_mask : 7; /* bit0 M mailbox, bit1 C cpu block, bit2 rc (the reply buffer holds about 17 lines: pick one section per call) */

	if (!port_ok(port, "M3DUMP") || (reset_run(), !need_state(port, ST_H3K | ST_H4A | ST_RCFG, "M3DUMP")))
		return;
	set_step("m3dump");
	/* +0x810..+0x83f: the M3 inbox pop (+0x810) and the AP receive registers (+0x830); a read pops, so they are shown as --------; the old skip of 0x830 only popped the M3 inbox from the AP side and set bit19 (w4 mailbox RE) */
	/* (old text) +0x830..+0x83f are the receive registers: a read pops the message, so they are shown as -------- */
	if (sel & 1) {
		dump_range("M", M3_MB, 0, 0x200, 0xffff, 0xffff);
		dump_range("M", M3_MB, 0x800, 0x840, 0x810, 0x840);
	}
	if (sel & 2)
		dump_range("C", M3_CC, 0, 0x200, 0xffff, 0xffff);
	if (sel & 4)
		dump_range("rc", fw_win[port - 2].text + ACIO_RC, 0, 0x100, 0xffff, 0xffff);
	if (T.fault)
		tfinal("TBV M3DUMP FAIL fault=0x%lx", (unsigned long)T.fault);
	else
		tfinal("TBV M3DUMP PASS ps_cio=0x%08x", (unsigned)t_read32(NULL, M3_PS_CIO));
}

/* "tb m3sram <port> <hexoff>": read only, 0x200 bytes of the M3 __DATA SRAM at 0x2a9080000+off (needs rcfg: SRAM faults before edge 1). */
static void cmd_m3sram(unsigned port)
{
	unsigned off = arg_mask & 0xffffe00u;

	if (!port_ok(port, "M3SRAM") || (reset_run(), !need_state(port, ST_H3K | ST_H4A | ST_RCFG, "M3SRAM")))
		return;
	set_step("m3sram");
	dump_range("D", 0x2a9080000ULL + off, 0, 0x200, 0xffff, 0xffff);
	if (T.fault)
		tfinal("TBV M3SRAM FAIL fault=0x%lx", (unsigned long)T.fault);
	else
		tfinal("TBV M3SRAM PASS off=0x%x", off);
}

/* "tb m3log <port> [ms]": the M3 syslog lines kept since `tb m3fast <port> 600` (flag 0x400), after pumping the outbox for up to
 * ms (hex) milliseconds; prints the next lines not yet shown (the reply holds about 14), so repeat until pending=0. */
static void cmd_m3log(unsigned port)
{
	u64 end = get_ticks() + (u64)arg_mask * mrs(CNTFRQ_EL0) / 1000u;
	unsigned k = 0, drop = 0;

	if (!port_ok(port, "M3LOG"))
		return;
	reset_run();
	set_step("m3log");
	if (!SL.on) {
		tfinal("TBV M3LOG FAIL stage=off (tb m3fast %u 600 first; tb off ends it) lines=%u", port, SL.lines);
		return;
	}
	do
		sl_pump();
	while (!T.fault && get_ticks() < end);
	if (SL.lines - SL.shown > SL_NL) {
		drop = SL.lines - SL.shown - SL_NL;
		SL.shown = SL.lines - SL_NL;
	}
	for (; SL.shown < SL.lines && k < 13; SL.shown++, k++)
		tw("M3LOG %u %s", SL.shown, SL.l[SL.shown % SL_NL]);
	tfinal("TBV M3LOG %s lines=%u shown=%u pending=%u dropped=%u acks=%u entries=%u size=%u iova=0x%lx mapped=%d notread=%u", T.fault ? "FAIL" : "PASS", SL.lines, k,
	       SL.lines - SL.shown, drop, SL.acks, SL.n, SL.sz, (unsigned long)SL.iova, SL.mapped, SL.notmapped);
}

/* ---- tb enum <port> [flags]: the connection manager on ring 0 (after `tb ring0`): host lane adapters, link to the
 * device, the chain below it (tbcore/obcm_enum, macOS order). Volatile config-space writes only.
 * flags (hex): 1 = probe only (no unlock, no enumeration), 2 = no obcm enumeration after the first device read, 4 = no cable word,
 * 20 = no TMU (diagnosis only). By default TMU mode 4 is set up inside the enumeration for every device router, before its
 * configuration-valid write (obcm_policy_tmu_setup, the macOS finishTMUSetup + enableTMU order; HW tb5dp-s5: with it XDR A holds a
 * stable picture); one `TBMON enum: tmu` line per router. 10 (its switch before it became the default) is accepted and changes nothing.
 * Transport: the h5 rings (8 entries each). TX slot buffers at EN_TXB + 256 * slot; all 8 RX descriptors get a
 * buffer at H5_RXB + 256 * i (h5 posted 0..3 and consumed 0). Plug events are acknowledged (notification event 7,
 * PG 2 plug / 3 unplug); notifications (pdf 3) that arrive for a pending request are handed back as its error. */
#define EN_TXB 0xc00u
#define EN_NENT 8u
#define EN_NPLUG 16u
static struct {
	struct h5ctx *c;
	unsigned tx, rx_tail, rx_head;
	unsigned nplug, nnotif, nother;
	struct { uint64_t route; uint8_t adapter, unplug; } plug[EN_NPLUG];
	uint32_t last_notif;
} EN;

static void en_rx_post(unsigned i)
{
	volatile uint32_t *rxd = (volatile uint32_t *)((uint8_t *)EN.c->data + H5_RXD) + 4 * i;
	uint64_t b = EN.c->iova + H5_RXB + (uint64_t)i * H5_FRAME;

	rxd[0] = (uint32_t)b;
	rxd[1] = (uint32_t)(b >> 32);
	rxd[2] = (0x4u << 20) | (0x8u << 20); /* POSTED | INTERRUPT */
	rxd[3] = 0;
}

static void en_rx_kick(void)
{
	dc_civac_range((uint8_t *)EN.c->data + H5_RXD, 16 * EN_NENT);
	sysop("dsb sy");
	w32(EN.c->nhi + nhi_rx_desc(0) + NHI_DESC_INDEX, EN.rx_head);
}

/* 0 = sent and completed (TX consumer reached the producer), else a negative code */
static int en_tx(const uint8_t *f, size_t n, unsigned pdf)
{
	volatile uint32_t *txd;
	unsigned slot = EN.tx % EN_NENT, next = (EN.tx + 1) % EN_NENT;
	uint64_t b = EN.c->iova + EN_TXB + (uint64_t)slot * H5_FRAME;
	uint32_t idx = 0;
	u64 end;

	if (n > H5_FRAME)
		return TB_ERR_INVAL;
	memcpy((uint8_t *)EN.c->data + EN_TXB + slot * H5_FRAME, f, n);
	txd = (volatile uint32_t *)((uint8_t *)EN.c->data + H5_TXD) + 4 * slot;
	txd[0] = (uint32_t)b;
	txd[1] = (uint32_t)(b >> 32);
	txd[2] = (uint32_t)n | (pdf << 12) | (pdf << 16) | (0x4u << 20) | (0x8u << 20);
	txd[3] = 0;
	dc_civac_range(EN.c->data, H5_SZ);
	sysop("dsb sy");
	EN.tx = next;
	w32(EN.c->nhi + nhi_tx_desc(0) + NHI_DESC_INDEX, nhi_tx_index_word((uint16_t)next, 0));
	end = get_ticks() + mrs(CNTFRQ_EL0) / 10; /* 100 ms failure ceiling */
	do {
		idx = t_read32(NULL, EN.c->nhi + nhi_tx_desc(0) + NHI_DESC_INDEX);
	} while ((idx & 0xffff) != next && !T.fault && get_ticks() < end);
	if ((idx & 0xffff) != next || T.fault) {
		tw("TBMON enum: tx stuck slot=%u idx=0x%08x", slot, (unsigned)idx);
		return TB_ERR_TIMEOUT;
	}
	return TB_OK;
}

/* Acks go out without the cm bit (HW tb5-w6a-7: an ack sent with the bit taken over from the event came straight back to us and
 * the router kept repeating the event every notification timeout, ROUTER_CS_4 bits 7:0 = 10 ms). */
static void en_ack_plug(const struct obcm_plug *p)
{
	struct obcm_notif a = {p->route & ~OBCM_ROUTE_CM, 7, p->adapter, p->unplug ? OBCM_NOTIF_PG_UNPLUG : OBCM_NOTIF_PG_PLUG};
	uint8_t f[OBCM_SHORT_FRAME];
	int n = obcm_encode_notif(f, sizeof f, &a);

	if (n > 0)
		en_tx(f, (size_t)n, OBCM_PDF_NOTIFICATION);
}

/* One received frame, if any: 1 = a frame is in buf (len, pdf), 0 = nothing completed */
static int en_rx_one(uint8_t *buf, size_t *len, unsigned *pdf)
{
	volatile uint32_t *rxd = (volatile uint32_t *)((uint8_t *)EN.c->data + H5_RXD) + 4 * EN.rx_tail;
	uint32_t w;
	size_t n;

	dc_civac_range((uint8_t *)EN.c->data + H5_RXD + 16 * EN.rx_tail, 16);
	w = rxd[2];
	if (!(w & (1u << 21)))
		return 0;
	n = w & 0xfff;
	if (n > H5_FRAME)
		n = H5_FRAME;
	dc_civac_range((uint8_t *)EN.c->data + H5_RXB + EN.rx_tail * H5_FRAME, H5_FRAME);
	memcpy(buf, (uint8_t *)EN.c->data + H5_RXB + EN.rx_tail * H5_FRAME, n);
	*len = n;
	*pdf = (w >> 12) & 0xf;
	EN.rx_tail = (EN.rx_tail + 1) % EN_NENT;
	en_rx_post(EN.rx_head);
	EN.rx_head = (EN.rx_head + 1) % EN_NENT;
	en_rx_kick();
	return 1;
}

/* Frames that are not a response: plug events (logged, recorded, acknowledged), notifications, anything else. */
static void en_side(const uint8_t *f, size_t n, unsigned pdf)
{
	if (pdf == OBCM_PDF_PLUG_EVENT) {
		struct obcm_plug p;

		if (obcm_decode_plug(f, n, &p) == TB_OK) {
			if (EN.nplug < EN_NPLUG) {
				EN.plug[EN.nplug].route = p.route & ~OBCM_ROUTE_CM;
				EN.plug[EN.nplug].adapter = p.adapter;
				EN.plug[EN.nplug].unplug = p.unplug;
			}
			EN.nplug++;
			tw("TBMON enum: plug route=0x%lx adp=%u %s t=%luus", (unsigned long)(p.route & ~OBCM_ROUTE_CM), (unsigned)p.adapter, p.unplug ? "unplug" : "plug", step_us());
			en_ack_plug(&p);
			return;
		}
	}
	if (pdf == OBCM_PDF_NOTIFICATION) {
		struct obcm_notif m;

		if (obcm_decode_notif(f, n, &m) == TB_OK) {
			if (m.event_code >= 0x20) { /* a notification (not an error): notification ack, pdf 4, the route header only */
				uint8_t a[12];
				uint64_t rt = m.route & ~OBCM_ROUTE_CM;
				uint32_t crc;

				a[0] = (uint8_t)(rt >> 56); a[1] = (uint8_t)(rt >> 48); a[2] = (uint8_t)(rt >> 40); a[3] = (uint8_t)(rt >> 32);
				a[4] = (uint8_t)(rt >> 24); a[5] = (uint8_t)(rt >> 16); a[6] = (uint8_t)(rt >> 8); a[7] = (uint8_t)rt;
				crc = obcm_crc32c(a, 8);
				a[8] = (uint8_t)(crc >> 24); a[9] = (uint8_t)(crc >> 16); a[10] = (uint8_t)(crc >> 8); a[11] = (uint8_t)crc;
				en_tx(a, sizeof a, OBCM_PDF_ERROR_ACK);
			}
			EN.nnotif++;
			EN.last_notif = (uint32_t)m.event_code | (uint32_t)m.adapter << 8 | (uint32_t)m.pg << 30;
			tw("TBMON enum: notif route=0x%lx ev=0x%x adp=%u pg=%u", (unsigned long)(m.route & ~OBCM_ROUTE_CM), (unsigned)m.event_code, (unsigned)m.adapter, (unsigned)m.pg);
			return;
		}
	}
	EN.nother++;
	tw("TBMON enum: frame pdf=%u len=%u %08x %08x %08x", pdf, (unsigned)n, n >= 4 ? (unsigned)__builtin_bswap32(((const uint32_t *)f)[0]) : 0u,
	   n >= 8 ? (unsigned)__builtin_bswap32(((const uint32_t *)f)[1]) : 0u, n >= 12 ? (unsigned)__builtin_bswap32(((const uint32_t *)f)[2]) : 0u);
}

/* Drain everything that already arrived (plug events, notifications). */
static void en_drain(void)
{
	uint8_t f[H5_FRAME];
	size_t n;
	unsigned pdf;

	while (en_rx_one(f, &n, &pdf))
		en_side(f, n, pdf);
	sl_pump();
}

/* obcm_xport.xfer: one request, wait for the read / write response; a notification meanwhile is the request's error */
static int en_xfer(void *ctx, const uint8_t *req, size_t reqlen, uint8_t pdf, uint8_t *resp, size_t cap, size_t *resplen, uint8_t *resp_pdf, uint32_t timeout_us)
{
	uint8_t f[H5_FRAME];
	size_t n;
	unsigned p;
	u64 end;
	int r;

	(void)ctx;
	if ((r = en_tx(req, reqlen, pdf)))
		return r;
	end = get_ticks() + (u64)timeout_us * mrs(CNTFRQ_EL0) / 1000000u + 1;
	while (get_ticks() < end && !T.fault) {
		if (!en_rx_one(f, &n, &p)) {
			sl_pump(); /* a firmware log line not taken off its ring can hold up the firmware's answer */
			continue;
		}
		/* an error notification (event code below 0x20, not the plug ack 7) is the answer (HW tb5-w6a-3: a read of route 0x1 is answered by
		 * route 0 with ERR_CONN on adapter 1);
		 * other notifications (HW tb5-w6a-2: event 0x21 on adapter 1 between a write and its response) are side events */
		if (p == OBCM_PDF_NOTIFICATION && n >= 12 && f[11] < 0x20 && f[11] != 7) {
			en_side(f, n, p);
			p = OBCM_PDF_ERROR_ACK; /* obcm_cfg: device error, raw word kept in last_error */
			tw("TBMON enum: error for request pdf=%u %08x %08x %08x", pdf, reqlen >= 4 ? (unsigned)__builtin_bswap32(((const uint32_t *)req)[0]) : 0u,
			   reqlen >= 8 ? (unsigned)__builtin_bswap32(((const uint32_t *)req)[1]) : 0u, reqlen >= 12 ? (unsigned)__builtin_bswap32(((const uint32_t *)req)[2]) : 0u);
		}
		if (p == pdf || p == OBCM_PDF_ERROR_ACK) {
			if (n > cap)
				n = cap;
			memcpy(resp, f, n);
			*resplen = n;
			*resp_pdf = (uint8_t)p;
			return TB_OK;
		}
		en_side(f, n, p);
	}
	return TB_ERR_TIMEOUT;
}

static const struct obcm_xport en_xp = {NULL, en_xfer};

static int en_find_cap(struct obcm_cfg *cfg, uint64_t route, unsigned adp, unsigned id, unsigned *off)
{
	uint32_t v;
	unsigned ptr, k;
	int r = obcm_cfg_read(cfg, route, OBCM_SPACE_ADAPTER, (uint8_t)adp, OBCM_ADP_CS_1, 1, &v);

	*off = 0;
	if (r)
		return r;
	for (ptr = v & 0xff, k = 0; ptr && k < 16; k++) {
		if ((r = obcm_cfg_read(cfg, route, OBCM_SPACE_ADAPTER, (uint8_t)adp, (uint16_t)ptr, 1, &v)))
			return r;
		if (((v >> 8) & 0xff) == id) {
			*off = ptr;
			return 0;
		}
		ptr = v & 0xff;
	}
	return 0;
}

/* One line per lane adapter: ADP_CS_4 (LCK), lane cap CS_0/CS_1 (state, width, speed), USB4 port cap CS_18/CS_19 */
static int en_lane(struct obcm_cfg *cfg, uint64_t route, unsigned a, uint32_t *cs1_out, uint32_t *cs4_out)
{
	uint32_t h[8] = {0}, l[2] = {0}, u[2] = {0};
	unsigned lc = 0, uc = 0;
	int r = obcm_cfg_read(cfg, route, OBCM_SPACE_ADAPTER, (uint8_t)a, 0, 8, h);

	if (!r)
		r = en_find_cap(cfg, route, a, OBCM_CAPID_LANE, &lc);
	if (!r && lc)
		r = obcm_cfg_read(cfg, route, OBCM_SPACE_ADAPTER, (uint8_t)a, (uint16_t)lc, 2, l);
	if (!r)
		r = en_find_cap(cfg, route, a, OBCM_CAPID_USB4_PORT, &uc);
	if (!r && uc)
		r = obcm_cfg_read(cfg, route, OBCM_SPACE_ADAPTER, (uint8_t)a, (uint16_t)(uc + OBCM_PORTCAP_CS18), 2, u);
	tw("TBMON enum: r%lx a%u r=%d cs0-4=%08x %08x %08x %08x %08x lane@%x %08x %08x st=%u w=%u spd=%u usb4@%x cs18=%08x cs19=%08x", (unsigned long)route, a, r, (unsigned)h[0], (unsigned)h[1],
	   (unsigned)h[2], (unsigned)h[3], (unsigned)h[4], lc, (unsigned)l[0], (unsigned)l[1], (unsigned)((l[1] >> 26) & 0xf), (unsigned)((l[1] >> 20) & 0x3f), (unsigned)((l[1] >> 16) & 0xf), uc,
	   (unsigned)u[0], (unsigned)u[1]);
	if (cs1_out)
		*cs1_out = l[1];
	if (cs4_out)
		*cs4_out = h[4];
	return r ? r : (lc ? 0 : TB_ERR_INVAL);
}

/* host static data of the acio node (ADT): portmap, port-defaults, vid-did, spec-version, link defaults, DROM */
static int en_host_static(unsigned port, struct obcm_host_static *hs)
{
	char path[24];
	int off;
	u32 len = 0;
	const u32 *p;

	memset(hs, 0, sizeof *hs);
	snprintf(path, sizeof path, "/arm-io/acio%u", port - 1);
	off = adt_path_offset(adt, path);
	if (off < 0)
		return -1;
	if (!(p = adt_getprop(adt, off, "portmap", &len)) || len < 4 || len / 4 >= OBCM_ENUM_MAX_ADAPTERS)
		return -2;
	hs->portmap = (const uint32_t *)p;
	hs->nports = len / 4;
	if ((p = adt_getprop(adt, off, "port-defaults", &len)) && len / 4 == hs->nports)
		hs->port_defaults = (const uint32_t *)p;
	if (!(p = adt_getprop(adt, off, "vid-did", &len)) || len < 4)
		return -3;
	hs->vid = (uint16_t)(*p & 0xffff);
	hs->did = (uint16_t)(*p >> 16);
	if ((p = adt_getprop(adt, off, "spec-version", &len)) && len >= 4)
		hs->spec_version = *p;
	if ((p = adt_getprop(adt, off, "link-width-default", &len)) && len >= 4)
		hs->link_width_default = *p;
	if ((p = adt_getprop(adt, off, "link-speed-default", &len)) && len >= 4)
		hs->link_speed_default = *p;
	if ((p = adt_getprop(adt, off, "thunderbolt-drom", &len)) && len)
		hs->drom = (const uint8_t *)p, hs->drom_len = len;
	return 0;
}

/* Apple VSE cable word (host router VSE+1, tbcore/cable_word.h) from the port controller's Data Status (0x5f). macOS writes it when the
 * cable state changes; whether the M3 needs it before it trains the link is what this tests. 0 = written or already equal. */
static int en_cable_word(struct obcm_cfg *cfg, unsigned port)
{
	const struct tbmon_plat *pl = tbmon_glue_plat();
	uint8_t b[4] = {0};
	uint32_t raw, n, word, v[3] = {0}, hdr, rb = 0;
	unsigned ptr, k, vse = 0;
	struct cable_state cs;
	int r;

	if (!pl || !pl->hpm || !pl->hpm->read_reg || pl->hpm->read_reg(pl->hpm->ctx, port, 0x5f, b, 4)) {
		tw("TBMON enum: cable word: hpm read failed");
		return -1;
	}
	raw = (uint32_t)b[0] | (uint32_t)b[1] << 8 | (uint32_t)b[2] << 16 | (uint32_t)b[3] << 24;
	n = hpm_data_status_normalise(raw, 0);
	cable_state_from_hpm(&cs, n);
	word = cable_word_build(&cs, 0);
	if ((r = obcm_cfg_read(cfg, 0, OBCM_SPACE_ROUTER, 0, OBCM_ROUTER_CS_1, 1, &hdr)))
		return r;
	for (ptr = hdr & 0xff, k = 0; ptr && k < 16; k++) {
		if ((r = obcm_cfg_read(cfg, 0, OBCM_SPACE_ROUTER, 0, (uint16_t)ptr, 1, &hdr)))
			return r;
		tw("TBMON enum: host router cap @0x%x = 0x%08x", ptr, (unsigned)hdr);
		if ((hdr & 0xffff00u) == 0x500u) {
			vse = ptr;
			break;
		}
		ptr = hdr & 0xff;
	}
	if (!vse) {
		tw("TBMON enum: cable word: no VSE (data=0x%08x n=0x%08x word=0x%08x)", (unsigned)raw, (unsigned)n, (unsigned)word);
		return -2;
	}
	obcm_cfg_read(cfg, 0, OBCM_SPACE_ROUTER, 0, (uint16_t)vse, 3, v);
	r = 0;
	if (v[1] != word)
		r = obcm_cfg_write(cfg, 0, OBCM_SPACE_ROUTER, 0, (uint16_t)(vse + 1), 1, &word);
	obcm_cfg_read(cfg, 0, OBCM_SPACE_ROUTER, 0, (uint16_t)(vse + 1), 1, &rb);
	tw("TBMON enum: cable word data=0x%08x n=0x%08x conn=%d gen=%d spd=%d orient=%d active=%d asym=%d word=0x%08x vse@0x%x %08x %08x %08x write r=%d readback=0x%08x t=%luus",
	   (unsigned)raw, (unsigned)n, cs.connected, cs.cio_generation, cs.cable_speed, cs.orientation, cs.active, cs.asymmetric, (unsigned)word, vse, (unsigned)v[0], (unsigned)v[1], (unsigned)v[2], r,
	   (unsigned)rb, step_us());
	return r;
}

/* M3 state, and what it queued for the AP (popped and logged, never answered) */
static void en_m3_state(const char *tag)
{
	uint64_t rc = fw_win[0].text + ACIO_RC;
	unsigned k;

	tw("TBMON enum m3 %s: rc+0c=0x%08x rc+a8=0x%08x C+28=0x%08x C+44=0x%08x M+110=0x%08x M+114=0x%08x t=%luus", tag, (unsigned)t_read32(NULL, rc + 0xc), (unsigned)t_read32(NULL, rc + 0xa8),
	   (unsigned)t_read32(NULL, M3_CC + 0x28), (unsigned)t_read32(NULL, M3_CC + 0x44), (unsigned)t_read32(NULL, M3_MB + 0x110), (unsigned)t_read32(NULL, M3_MB + 0x114), step_us());
	for (k = 0; k < 8 && !T.fault && !m3_empty(); k++) {
		uint64_t m0, m1;

		m3_pop(&m0, &m1);
		tw("TBMON enum m3 rx%u: %016lx %016lx ep=%u type=0x%x", k, (unsigned long)m0, (unsigned long)m1, (unsigned)(m1 & 0xff), (unsigned)(m0 >> 52));
	}
}

/* The model of the last `tb enum` and its config context stay for `tb tun` (they live until the next `tb enum`). */
static struct obcm_cfg en_cfg;
static struct obcm_enum *en_e;
static struct obcm_tun *en_t;
/* `tb enum <port>` (not with flag 20): the TMU setup runs inside the enumeration (obcm_policy_attach_tmu: macOS linkAll calls
 * finishTMUSetup before finishConfigureRouter, and ignores its status). Lives with en_e. */
static struct obcm_policy *en_pol;
static const char *const en_post_name[] = {"none", "done", "skip-vendor", "skip-nohost", "skip-tspi", "timeout"};

static void cmd_enum(unsigned port)
{
	struct h5ctx *c = &H5[port - 2];
	struct obcm_host_static hs;
	struct obcm_enum *e;
	uint32_t rcs[8] = {0}, d[5] = {0}, cs1 = 0, cs4 = 0, last = 0xffffffffu;
	unsigned i, flags = arg_mask, st = 0, plug1 = 0, nerr = 0, nok = 0;
	unsigned long t_up = 0;
	u64 end;
	int r;

	if (!port_ok(port, "H7"))
		return;
	reset_run();
	if (!c->active || !c->tx_on || !c->rx_on || !(st_of[port - 2] & ST_M3UP)) {
		tfinal("TBV H7 FAIL stage=state (run tb m3fast %u 206 and tb ring0 %u first)", port, port);
		return;
	}
	set_step("enum");
	if (!en_valid[port - 2] || EN.c != c) {
		uint32_t ti = t_read32(NULL, c->nhi + nhi_tx_desc(0) + NHI_DESC_INDEX), ri = t_read32(NULL, c->nhi + nhi_rx_desc(0) + NHI_DESC_INDEX);

		memset(&EN, 0, sizeof EN);
		EN.c = c;
		EN.tx = ti & 0xffff;
		EN.rx_tail = 1; /* h5 consumed descriptor 0 */
		EN.rx_head = 4; /* h5 posted 0..3 */
		while ((EN.rx_head + 1) % EN_NENT != EN.rx_tail) {
			en_rx_post(EN.rx_head);
			EN.rx_head = (EN.rx_head + 1) % EN_NENT;
		}
		en_rx_kick();
		en_valid[port - 2] = 1;
		tw("TBMON enum: start tx_idx=0x%08x rx_idx=0x%08x -> tx=%u rx tail=%u head=%u flags=0x%x", (unsigned)ti, (unsigned)ri, EN.tx, EN.rx_tail, EN.rx_head, flags);
	} else {
		EN.nplug = EN.nnotif = EN.nother = 0;
		tw("TBMON enum: again tx=%u rx tail=%u head=%u flags=0x%x", EN.tx, EN.rx_tail, EN.rx_head, flags);
	}
	en_drain();
	obcm_cfg_init(&en_cfg, &g_ops, &en_xp, 50000);
	r = obcm_cfg_read(&en_cfg, 0, OBCM_SPACE_ROUTER, 0, 0, 8, rcs);
	tw("TBMON enum: host cs0-7 r=%d %08x %08x %08x %08x %08x %08x %08x %08x", r, (unsigned)rcs[0], (unsigned)rcs[1], (unsigned)rcs[2], (unsigned)rcs[3], (unsigned)rcs[4], (unsigned)rcs[5],
	   (unsigned)rcs[6], (unsigned)rcs[7]);
	if (r) {
		tfinal("TBV H7 FAIL stage=host-read r=%d last_error=0x%08x (tb off %u)", r, (unsigned)en_cfg.last_error, port);
		return;
	}
	/* Host router: ROUTER_CS_1..4 with the topology ID valid (CS_3 bit 31) and the CM version 0x20 (CS_4 15:8). HW tb5-w6a-2: until
	 * CS_3 V is set the host answers router-space reads only (adapter-space reads get no reply at all) and sends no plug events;
	 * after it, RR (CS_6 bit 24) is set and the DP IN plug events come, as in the macOS log. Who sets it under macOS: UNKNOWN. */
	if (!(rcs[3] & OBCM_CS3_VALID)) {
		uint32_t w[4] = {rcs[1], rcs[2], rcs[3] | OBCM_CS3_VALID, (rcs[4] & ~(0xffu << OBCM_CS4_CM_VERSION_SHIFT)) | (OBCM_CM_VERSION << OBCM_CS4_CM_VERSION_SHIFT)};

		r = obcm_cfg_write(&en_cfg, 0, OBCM_SPACE_ROUTER, 0, OBCM_ROUTER_CS_1, 4, w);
		obcm_cfg_read(&en_cfg, 0, OBCM_SPACE_ROUTER, 0, 0, 8, rcs);
		tw("TBMON enum: host configure r=%d -> cs3=%08x cs4=%08x cs6=%08x t=%luus", r, (unsigned)rcs[3], (unsigned)rcs[4], (unsigned)rcs[6], step_us());
		if (r) {
			tfinal("TBV H7 FAIL stage=host-configure r=%d last_error=0x%08x (tb off %u)", r, (unsigned)en_cfg.last_error, port);
			return;
		}
	}
	if (!(flags & 4))
		en_cable_word(&en_cfg, port);
	en_drain();
	for (i = 1; i <= 2; i++)
		en_lane(&en_cfg, 0, i, i == 1 ? &cs1 : NULL, i == 1 ? &cs4 : NULL);
	if (!(flags & 1)) {
		for (i = 1; i <= 2; i++) {
			uint32_t v;

			if (obcm_cfg_read(&en_cfg, 0, OBCM_SPACE_ADAPTER, (uint8_t)i, OBCM_ADP_CS_4, 1, &v) == TB_OK && (v & OBCM_ADP_CS_4_LCK)) {
				v &= ~OBCM_ADP_CS_4_LCK;
				r = obcm_cfg_write(&en_cfg, 0, OBCM_SPACE_ADAPTER, (uint8_t)i, OBCM_ADP_CS_4, 1, &v);
				tw("TBMON enum: unlock host a%u -> 0x%08x r=%d t=%luus", i, (unsigned)v, r, step_us());
			}
		}
	}
	/* link wait: the lane state of host adapter 1, or a plug event for it; ceiling 5 s (macOS: Gen4 training about 1 s) */
	end = get_ticks() + ((flags & 1) ? 1 : 5) * mrs(CNTFRQ_EL0);
	{
		unsigned lc = 0;

		en_find_cap(&en_cfg, 0, 1, OBCM_CAPID_LANE, &lc);
		while (lc && get_ticks() < end && !T.fault) {
			en_drain();
			for (i = 0; i < EN.nplug && i < EN_NPLUG; i++)
				if (EN.plug[i].route == 0 && EN.plug[i].adapter == 1 && !EN.plug[i].unplug)
					plug1 = 1;
			if ((r = obcm_cfg_read(&en_cfg, 0, OBCM_SPACE_ADAPTER, 1, (uint16_t)(lc + 1), 1, &cs1))) {
				if (!nerr++)
					en_m3_state("first read error");
				if (nerr == 1 || nerr % 50 == 0)
					tw("TBMON enum: host a1 lane read r=%d n=%u t=%luus", r, nerr, step_us());
				continue;
			}
			if (nerr && !nok++)
				tw("TBMON enum: host a1 lane reads answer again after %u errors t=%luus", nerr, step_us());
			st = (cs1 >> 26) & 0xf;
			if (cs1 != last) {
				tw("TBMON enum: host a1 lane cs1=0x%08x st=%u w=%u spd=%u t=%luus", (unsigned)cs1, st, (unsigned)((cs1 >> 20) & 0x3f), (unsigned)((cs1 >> 16) & 0xf), step_us());
				last = cs1;
			}
			if ((st >= OBCM_LANE_STATE_CL0 && st <= OBCM_LANE_STATE_UP_MAX) || plug1) {
				t_up = step_us();
				break;
			}
			udelay(1000); /* poll interval of a bounded wait (the ceiling is `end`) */
		}
	}
	en_drain();
	en_m3_state("after link wait");
	r = obcm_cfg_read(&en_cfg, 1, OBCM_SPACE_ROUTER, 0, 0, 5, d);
	tw("TBMON enum: route 0x1 cs0-4 r=%d last_error=0x%08x %08x %08x %08x %08x %08x link st=%u plug1=%u up_t=%luus plugs=%u notifs=%u", r, (unsigned)en_cfg.last_error, (unsigned)d[0],
	   (unsigned)d[1], (unsigned)d[2], (unsigned)d[3], (unsigned)d[4], st, plug1, t_up, EN.nplug, EN.nnotif);
	if (r) {
		tfinal("TBV H7 FAIL stage=device-read route=0x1 r=%d last_error=0x%08x lane_st=%u plug1=%u host_a1_cs4=0x%08x (tb off %u)", r, (unsigned)en_cfg.last_error, st, plug1, (unsigned)cs4, port);
		return;
	}
	if (flags & 3) {
		tfinal("TBV H7 PASS route=0x1 vid=%04x did=%04x (enumeration not run: flags=0x%x) (tb off %u)", (unsigned)(d[0] & 0xffff), (unsigned)(d[0] >> 16), flags, port);
		return;
	}
	/* H8: the chain, with the connection manager (tbcore/obcm_enum) */
	if ((r = en_host_static(port, &hs))) {
		tfinal("TBV H7 PASS route=0x1 vid=%04x did=%04x; TBV H8 FAIL stage=adt r=%d (tb off %u)", (unsigned)(d[0] & 0xffff), (unsigned)(d[0] >> 16), r, port);
		return;
	}
	if (en_t) {
		obcm_tun_destroy(en_t);
		en_t = NULL;
	}
	if (en_pol) {
		obcm_policy_destroy(en_pol);
		en_pol = NULL;
	}
	if (en_e) {
		obcm_enum_destroy(en_e);
		en_e = NULL;
	}
	e = obcm_enum_create(&en_cfg, NULL);
	if (!e) {
		tfinal("TBV H7 PASS route=0x1 vid=%04x did=%04x; TBV H8 FAIL stage=alloc (tb off %u)", (unsigned)(d[0] & 0xffff), (unsigned)(d[0] >> 16), port);
		return;
	}
	if (!(flags & 0x20)) {
		en_pol = obcm_policy_create(e, NULL);
		if (en_pol)
			obcm_policy_attach_tmu(en_pol);
		tw("TBMON enum: TMU inside the enumeration (before CV, macOS order): %s", en_pol ? "on" : "alloc failed, off");
	} else {
		tw("TBMON enum: TMU not set up (flag 20, diagnosis): `tb tmu` reads it");
	}
	set_step("obcm");
	r = obcm_enum_run(e, &hs);
	en_drain();
	tw("TBMON enum: obcm_enum_run r=%d routers=%u lost=%u unsupported=%u bonded=%u last_error=%d t=%luus", r, e->nrt, e->lost, e->unsupported, e->bonded, e->last_error, step_us());
	if (en_pol) {
		for (i = 1; i < e->nrt && i < OBCM_ENUM_MAX_ROUTERS; i++)
			if (e->rt[i].used)
				tw("TBMON enum: tmu r%lx mode %u post %s root_ns 0x%lx", (unsigned long)e->rt[i].route, en_pol->tmu_mode[i],
				   en_post_name[en_pol->tmu_post[i] < 6 ? en_pol->tmu_post[i] : 0], (unsigned long)en_pol->tmu_post_ns[i]);
		tw("TBMON enum: tmu host_cap 0x%x nocap %u unsup %u failed %u", e->rt[0].tmu_cap, en_pol->tmu_nocap, en_pol->tmu_unsup, en_pol->tmu_failed);
	}
	{
		char ids[96];
		size_t l = 0;
		unsigned nd = 0;

		ids[0] = 0;
		for (i = 0; i < e->nrt && i < OBCM_ENUM_MAX_ROUTERS; i++) {
			const struct obcm_router *rt = &e->rt[i];

			if (!rt->used)
				continue;
			tw("TBMON enum: router %u route=0x%lx depth=%u vid=%04x did=%04x up=%u max=%u v2=%u drom=%u vendor=%04x model=%04x configured=%u", i, (unsigned long)rt->route, rt->depth, rt->vid,
			   rt->did, rt->upstream, rt->max_adapter, rt->v2, rt->drom_ok, rt->vendor_id, rt->model_id, rt->configured);
			if (!rt->is_host && l < sizeof ids - 24) {
				l += (size_t)snprintf(ids + l, sizeof ids - l, " %lx=%04x:%04x", (unsigned long)rt->route, rt->vid, rt->did);
				nd++;
			}
		}
		en_e = e; /* kept for tb tun */
		tfinal("TBV H7 PASS route=0x1 vid=%04x did=%04x; TBV H8 %s routers=%u%s r=%d (tb off %u)", (unsigned)(d[0] & 0xffff), (unsigned)(d[0] >> 16), nd >= 3 ? "PASS" : "FAIL", nd, ids, r,
		       port);
	}
}

/* ---- tb route / tb csv / tb csr / tb csw <port> <hex>: raw ring-0 config access for bring-up (after tb enum set the transport up).
 * route: the route string for csr/csw (default 0). csv: the value csw writes.
 * csr/csw hex = space << 28 | adapter << 20 | dwords << 14 | dword offset (14 bits); csr prints up to 8 dwords. */
static uint64_t cs_route;
static uint32_t cs_val;

static void cmd_cs(unsigned port, int write)
{
	struct obcm_cfg cfg;
	uint32_t v[8] = {0}, a = arg_mask;
	unsigned sp = a >> 28, adp = (a >> 20) & 0x3f, n = (a >> 14) & 0x3f, off = a & 0x3fff;
	int r;

	if (!port_ok(port, "CS"))
		return;
	reset_run();
	if (!en_valid[port - 2] || EN.c != &H5[port - 2]) {
		tfinal("TBV CS FAIL stage=state (tb enum %u 1 first)", port);
		return;
	}
	if (!n)
		n = 1;
	if (n > 8)
		n = 8;
	obcm_cfg_init(&cfg, &g_ops, &en_xp, 20000);
	en_drain();
	if (write) {
		r = obcm_cfg_write(&cfg, cs_route, (uint8_t)sp, (uint8_t)adp, (uint16_t)off, 1, &cs_val);
		tfinal("TBV CSW r=%d route=0x%lx sp=%u adp=%u off=0x%x val=0x%08x err=0x%08x", r, (unsigned long)cs_route, sp, adp, off, (unsigned)cs_val, (unsigned)cfg.last_error);
		return;
	}
	r = obcm_cfg_read(&cfg, cs_route, (uint8_t)sp, (uint8_t)adp, (uint16_t)off, n, v);
	tfinal("TBV CSR r=%d route=0x%lx sp=%u adp=%u off=0x%x: %08x %08x %08x %08x %08x %08x %08x %08x err=0x%08x", r, (unsigned long)cs_route, sp, adp, off, (unsigned)v[0], (unsigned)v[1],
	       (unsigned)v[2], (unsigned)v[3], (unsigned)v[4], (unsigned)v[5], (unsigned)v[6], (unsigned)v[7], (unsigned)cfg.last_error);
}

/* ---- tb tun <port> <mask>: tunnels on the model the last `tb enum` left: tbcore/obcm_tunnel builds the paths (macOS order), then the
 * adapter enables. mask (hex): 1 = PCIe (host PCIe down -> route 0x1 PCIe up), 2 = USB3 (host USB3 down -> route 0x1 USB3 up),
 * 4 = DP (host first DP IN -> route 0x301 first DP OUT), 10 = close every open tunnel (adapter enables off first, then the paths).
 * Ends as the macOS capture (h0-tb5 log-tb): PCIe host 3 -> dock 9, USB3 host 4 -> dock 0x14, DP host 5 -> XDR1 (0x301) 0xb.
 * Adapter registers in the adapter capability (id 4), USB4 specification layout (INFERRED: not seen from macOS; every write is read back
 * and printed): PCIe CS_0 bit 31 PE; USB3 CS_0 bit 31 PE, bit 30 V, CS_4 bit 7 ULV; DP CS_0 bits 26:16 video HopID, bit 31 VE, bit 30 AE,
 * CS_1 bits 10:0 AUX TX HopID, 21:11 AUX RX HopID, CS_2 bit 6 HPD. Volatile config-space writes only. */
#define EN_CAPID_ADAP 4u
#define EN_PE (1u << 31)
#define EN_USB3_V (1u << 30)
#define EN_DP_VE (1u << 31)
#define EN_DP_AE (1u << 30)
#define EN_DP_HPD (1u << 6)

static unsigned en_adp_of(const struct obcm_router *r, uint32_t type)
{
	unsigned a;

	for (a = 1; a <= r->max_adapter && a < OBCM_ENUM_MAX_ADAPTERS; a++)
		if (r->ad[a].present && (r->ad[a].type & OBCM_ADP_TYPE_MASK) == type)
			return a;
	return 0;
}

/* n dwords of the adapter capability from dword dw; 0 or a negative code (TB_ERR_INVAL: no adapter capability) */
static int en_adp_rd(uint64_t route, unsigned adp, unsigned dw, unsigned n, uint32_t *v)
{
	unsigned cap = 0;
	int r = en_find_cap(&en_cfg, route, adp, EN_CAPID_ADAP, &cap);

	if (r)
		return r;
	if (!cap)
		return TB_ERR_INVAL;
	return obcm_cfg_read(&en_cfg, route, OBCM_SPACE_ADAPTER, (uint8_t)adp, (uint16_t)(cap + dw), n, v);
}

static int en_adp_rmw(uint64_t route, unsigned adp, unsigned dw, uint32_t clr, uint32_t set, uint32_t *rb)
{
	unsigned cap = 0;
	uint32_t v;
	int r = en_find_cap(&en_cfg, route, adp, EN_CAPID_ADAP, &cap);

	*rb = 0;
	if (r)
		return r;
	if (!cap)
		return TB_ERR_INVAL;
	if ((r = obcm_cfg_read(&en_cfg, route, OBCM_SPACE_ADAPTER, (uint8_t)adp, (uint16_t)(cap + dw), 1, &v)))
		return r;
	v = (v & ~clr) | set;
	if ((r = obcm_cfg_write(&en_cfg, route, OBCM_SPACE_ADAPTER, (uint8_t)adp, (uint16_t)(cap + dw), 1, &v)))
		return r;
	return obcm_cfg_read(&en_cfg, route, OBCM_SPACE_ADAPTER, (uint8_t)adp, (uint16_t)(cap + dw), 1, rb);
}

static void en_tun_paths(const struct obcm_tunnel *tn)
{
	unsigned i, k;

	for (i = 0; i < tn->npaths; i++) {
		char b[160];
		size_t l = 0;
		const struct obcm_path *p = &tn->path[i];

		b[0] = 0;
		for (k = 0; k < p->nhops && l < sizeof b - 40; k++) {
			const struct obcm_hop *h = &p->hop[k];

			l += (size_t)snprintf(b + l, sizeof b - l, " %lx:%u/%u>%u/%u c%u n%u", (unsigned long)en_e->rt[h->router].route, h->in_adp, h->in_hop, h->out_adp, h->out_hop,
					      h->credits, h->nfc);
		}
		tw("TBMON tun: kind=%u path=%u type=%u active=%u%s", tn->kind, i, p->type, p->active, b);
	}
}

static int u3_regs(unsigned port, u64 *xh, u64 *cfgb, u64 *ph);   /* tb u3mux section */
static uint32_t u3_portsc_wait(u64 xh, unsigned long us, unsigned *ccs);

/* USB3 tunnel timeline (task H): for up to `us` the host USB3 adapter CS_4, the device USB3 adapter CS_4 (route dr) and, when xh is
 * given, PORTSC of the drd SS root port (port 2), one line with every change (first 12) and the end values. Diagnostic reads only. */
static void u3_watch(const char *tag, uint64_t dr, unsigned ha, unsigned da, u64 xh, unsigned long us)
{
	u64 t0 = get_ticks(), end = t0 + (u64)us * mrs(CNTFRQ_EL0) / 1000000u, op = xh ? xh + (t_read32(NULL, xh) & 0xff) : 0;
	uint32_t h = 0, d = 0, p = 0, lh = ~0u, ld = ~0u, lp = ~0u;
	char b[180];
	unsigned n = 0, k = 0, reads = 0;

	b[0] = 0;
	do {
		en_drain();
		if (en_adp_rd(0, ha, 4, 1, &h))
			h = 0xeeeeeeeeu;
		if (en_adp_rd(dr, da, 4, 1, &d))
			d = 0xeeeeeeeeu;
		p = op ? t_read32(NULL, op + 0x410) : 0;
		reads++;
		if (h != lh || d != ld || p != lp) {
			if (k < 12)
				n += (unsigned)snprintf(b + n, n < sizeof b ? sizeof b - n : 0, " %lu:%x/%x/%x", (unsigned long)ticks_to_usecs(get_ticks() - t0) / 1000u, (unsigned)((h >> 8) & 0xff),
							(unsigned)((d >> 8) & 0xff), (unsigned)((p >> 5) & 0xf));
			k++;
			lh = h; ld = d; lp = p;
		}
	} while (get_ticks() < end && !T.fault);
	tw("TBMON u3w %s: h_cs4=%08x d_cs4=%08x portsc2=%08x changes=%u reads=%u [ms:hcs4[15:8]/dcs4[15:8]/pls]%s", tag, (unsigned)h, (unsigned)d, (unsigned)p, k, reads, b);
}

/* The adapter enables of one open tunnel (on = 1) or their reverse (on = 0). Host adapter first, then the device adapter (USB3 enable:
 * device first, as macOS). */
static int en_tun_enable(const struct obcm_tunnel *tn, int on, char *res, size_t cap)
{
	uint64_t hr = 0, dr = en_e->rt[tn->dev_router].route;
	uint32_t a = 0, b = 0, c = 0, d = 0;
	int r1, r2, r3 = 0, r4 = 0;

	if (tn->kind == OBCM_TUN_PCIE || tn->kind == OBCM_TUN_USB3) {
		uint32_t en = tn->kind == OBCM_TUN_PCIE ? EN_PE : EN_PE | EN_USB3_V;

		if (tn->kind == OBCM_TUN_USB3 && on) { /* macOS USBUpAdapter::activateInternal: the device (up) adapter first, then the host (down) adapter */
			r2 = en_adp_rmw(dr, tn->dev_adp, 0, 0, en, &b);
			if (arg_mask & 0x100) /* macOS IOSleep(100) between the up and the down adapter enable: the 100 ms watched */
				u3_watch("up-enabled", dr, tn->host_adp, tn->dev_adp, 0, 100000);
			r1 = en_adp_rmw(hr, tn->host_adp, 0, 0, en, &a);
			if (arg_mask & 0x100)
				u3_watch("down-enabled", dr, tn->host_adp, tn->dev_adp, 0, 100000);
		} else {
			r1 = en_adp_rmw(hr, tn->host_adp, 0, on ? 0 : en, on ? en : 0, &a);
			r2 = en_adp_rmw(dr, tn->dev_adp, 0, on ? 0 : en, on ? en : 0, &b);
		}
		snprintf(res, cap, "h%u=%08x r%d d%u=%08x r%d", tn->host_adp, (unsigned)a, r1, tn->dev_adp, (unsigned)b, r2);
		return r1 ? r1 : r2;
	}
	/* DP: HopIDs (host end as obcm_tunnel reports them; device end: video in at the last video hop, AUX TX = the AUX RX path's first hop,
	 * AUX RX = the AUX TX path's last hop), then VE | AE */
	if (on) {
		const struct obcm_path *v = &tn->path[0], *tx = &tn->path[1], *rx = &tn->path[2];
		uint32_t dv = v->hop[v->nhops - 1].out_hop, dtx = rx->hop[0].in_hop, drx = tx->hop[tx->nhops - 1].out_hop;

		r1 = en_adp_rmw(hr, tn->host_adp, 0, 0x7ffu << 16, (uint32_t)tn->dp_video_hop << 16, &a);
		r2 = en_adp_rmw(hr, tn->host_adp, 1, 0x3fffffu, (uint32_t)tn->dp_aux_tx_hop | (uint32_t)tn->dp_aux_rx_hop << 11, &b);
		if (!r1 && !r2)
			r3 = en_adp_rmw(dr, tn->dev_adp, 0, 0x7ffu << 16, dv << 16, &c);
		if (!r1 && !r2 && !r3)
			r4 = en_adp_rmw(dr, tn->dev_adp, 1, 0x3fffffu, dtx | drx << 11, &d);
		if (!r1 && !r2 && !r3 && !r4) {
			r1 = en_adp_rmw(hr, tn->host_adp, 0, 0, EN_DP_VE | EN_DP_AE, &a);
			r3 = en_adp_rmw(dr, tn->dev_adp, 0, 0, EN_DP_VE | EN_DP_AE, &c);
		}
	} else {
		r1 = en_adp_rmw(hr, tn->host_adp, 0, EN_DP_VE | EN_DP_AE, 0, &a);
		r3 = en_adp_rmw(dr, tn->dev_adp, 0, EN_DP_VE | EN_DP_AE, 0, &c);
		r2 = en_adp_rd(hr, tn->host_adp, 1, 1, &b);
		r4 = en_adp_rd(dr, tn->dev_adp, 1, 1, &d);
	}
	snprintf(res, cap, "h%u=%08x/%08x d%u=%08x/%08x r%d/%d/%d/%d", tn->host_adp, (unsigned)a, (unsigned)b, tn->dev_adp, (unsigned)c, (unsigned)d, r1, r2, r3, r4);
	return r1 ? r1 : r2 ? r2 : r3 ? r3 : r4;
}

static const char *const en_kind_name[4] = {"?", "PCIE", "USB3", "DP"};
static unsigned port_of_tun = 2; /* the port of the running tb tun */

/* One tunnel: open + enables; appends "KIND PASS|FAIL ..." to sum */
/* tb tun <port> 0x82: USB3 bandwidth request on the host USB3 adapter, USB4 specification order (CS_2 CMR bit 31, wait CS_1 HCA bit 31,
 * ceiling 1.5 s; CS_2 allocated up 11:0 / down 23:12 in units of 512 << CS_3 scale (5:0) frames per 125 us; CMR clear). macOS 27.3 has no
 * such write in its USB adapter drivers (private RE tb5-wave7/E-usb3.md): a diagnostic, not the macOS path. 9000 Mb/s each way. */
static void en_usb3_bw(unsigned ha)
{
	uint32_t c1 = 0, c2 = 0, c2b = 0, c3 = 0;
	unsigned scale, bw, hca = 0;
	int r0, r1, r2;
	u64 end;

	en_adp_rd(0, ha, 3, 1, &c3);
	scale = c3 & 0x3fu;
	bw = (9000u * 125u + (512u << scale) - 1u) / (512u << scale);
	if (bw > 0xfffu)
		bw = 0xfffu;
	r0 = en_adp_rmw(0, ha, 2, 0, 1u << 31, &c2);
	end = get_ticks() + 3 * mrs(CNTFRQ_EL0) / 2;
	do {
		en_drain();
		if (!en_adp_rd(0, ha, 1, 1, &c1) && (c1 & (1u << 31))) {
			hca = 1;
			break;
		}
		udelay(1000); /* poll interval of a bounded wait (ceiling `end`) */
	} while (get_ticks() < end && !T.fault);
	r1 = en_adp_rmw(0, ha, 2, 0x00ffffffu, bw << 12 | bw, &c2b);
	r2 = en_adp_rmw(0, ha, 2, 1u << 31, 0, &c2b);
	en_adp_rd(0, ha, 1, 1, &c1);
	tw("TBMON tun: USB3 bw a%u scale=%u bw=0x%x cmr r=%d cs2=%08x hca=%u alloc r=%d clr r=%d cs1=%08x cs2=%08x t=%luus", ha, scale, bw, r0, (unsigned)c2, hca, r1, r2, (unsigned)c1, (unsigned)c2b,
	   step_us());
}

/* tb tun flag 0x200, DP only, before the paths: the USB4 DP CM handshake and capability exchange. macOS AppleThunderboltDPOutAdapter
 * configureDPCapabilities / doOpenSpecCMHandshake ("RMW DP_STATUS", "poll CMHS", KDK strings) and createPaths ("update DPO and DPI cached
 * local capabilities"); register layout from Linux drivers/thunderbolt (tb_regs.h DP_STATUS_CTRL = adapter cap + 6, CMHS bit 25, UF
 * bit 26; DP_LOCAL_CAP + 4, DP_REMOTE_CAP + 5; tunnel.c tb_dp_cm_handshake (3 s), tb_dp_xchg_caps: OUT remote = IN local, IN remote =
 * OUT local, both before the paths are activated). Without it the XDR DP OUT never answers an AUX request (tb dpaux counters,
 * tb5-w8j-6: 31 requests reached the XDR lane adapter, 0 replies left its DP OUT). */
static void en_dp_caps(uint64_t dev_route, unsigned ha, unsigned da)
{
	uint32_t st0 = 0, st = 0, li = 0, lo = 0, rbo = 0, rbi = 0;
	u64 end;
	int r0, r1, r2 = -1, r3 = -1, r4 = -1;

	set_step("tun-dpcaps");
	r0 = en_adp_rd(dev_route, da, 6, 1, &st0);
	r1 = r0 ? r0 : en_adp_rmw(dev_route, da, 6, 0, (1u << 26) | (1u << 25), &st);
	end = get_ticks() + 3 * mrs(CNTFRQ_EL0);
	while (!r1 && (st & (1u << 25)) && get_ticks() < end && !T.fault) {
		udelay(100); /* poll interval of a bounded wait (ceiling `end`, Linux 3 s) */
		en_drain();
		r1 = en_adp_rd(dev_route, da, 6, 1, &st);
	}
	if (!r1 && !(st & (1u << 25))) {
		r2 = en_adp_rd(0, ha, 4, 1, &li);
		r3 = r2 ? r2 : en_adp_rd(dev_route, da, 4, 1, &lo);
		if (!r3) {
			r4 = en_adp_rmw(dev_route, da, 5, 0xffffffffu, li, &rbo);
			if (!r4)
				r4 = en_adp_rmw(0, ha, 5, 0xffffffffu, lo, &rbi);
		}
	}
	en_drain();
	tw("TBMON tun: DP caps out r%lx a%u status %08x>%08x cmhs=%s r=%d/%d/%d/%d/%d in local=%08x out local=%08x out remote=%08x in remote=%08x t=%luus", (unsigned long)dev_route, da,
	   (unsigned)st0, (unsigned)st, (st & (1u << 25)) ? "stuck" : "done", r0, r1, r2, r3, r4, (unsigned)li, (unsigned)lo, (unsigned)rbo, (unsigned)rbi, step_us());
}

static void en_tun_one(unsigned kind, uint64_t dev_route, uint32_t htype, uint32_t dtype, char *sum, size_t *sl, size_t scap)
{
	struct obcm_router *dr = obcm_enum_find(en_e, dev_route);
	unsigned dev = dr ? (unsigned)(dr - en_e->rt) : 0, ha = en_adp_of(&en_e->rt[0], htype), da = dr ? en_adp_of(dr, dtype) : 0, id = 0;
	char res[120];
	uint32_t in2_before = 0;
	int r;

	res[0] = 0;
	if (!dr || !ha || !da) {
		*sl += (size_t)snprintf(sum + *sl, scap - *sl, " %s FAIL stage=topo dev=%d ha=%u da=%u;", en_kind_name[kind], dr ? (int)dev : -1, ha, da);
		return;
	}
	if (kind == OBCM_TUN_DP)
		en_adp_rd(0, ha, 2, 1, &in2_before); /* HPD at the DP IN before the tunnel exists */
	if (kind == OBCM_TUN_DP && (arg_mask & 0x200))
		en_dp_caps(dev_route, ha, da);
	r = obcm_tun_open(en_t, kind, dev, ha, da, &id);
	en_drain();
	if (r) {
		*sl += (size_t)snprintf(sum + *sl, scap - *sl, " %s FAIL stage=paths r=%d err=0x%08x;", en_kind_name[kind], r, (unsigned)en_cfg.last_error);
		return;
	}
	en_tun_paths(obcm_tun_get(en_t, id));
	if (kind == OBCM_TUN_USB3 && (arg_mask & 0x80))
		en_usb3_bw(ha);
	r = en_tun_enable(obcm_tun_get(en_t, id), 1, res, sizeof res);
	en_drain();
	tw("TBMON tun: %s enable r=%d %s t=%luus", en_kind_name[kind], r, res, step_us());
	if (kind == OBCM_TUN_DP && !r) { /* HPD at the DP IN (CS_2 bit 6), ceiling 2 s */
		uint32_t cs[7] = {0};
		u64 end = get_ticks() + 2 * mrs(CNTFRQ_EL0);
		uint32_t in2;
		unsigned hpd;
		int rr;

		do {
			en_drain();
			rr = en_adp_rd(0, ha, 0, 7, cs);
			if (!rr && (cs[2] & EN_DP_HPD))
				break;
			udelay(1000); /* poll interval of a bounded wait (ceiling `end`) */
		} while (get_ticks() < end && !T.fault);
		tw("TBMON tun: DP IN a%u r=%d cs0-6=%08x %08x %08x %08x %08x %08x %08x t=%luus", ha, rr, (unsigned)cs[0], (unsigned)cs[1], (unsigned)cs[2], (unsigned)cs[3], (unsigned)cs[4], (unsigned)cs[5],
		   (unsigned)cs[6], step_us());
		hpd = !rr && (cs[2] & EN_DP_HPD);
		in2 = cs[2];
		rr = en_adp_rd(dev_route, da, 0, 7, cs);
		tw("TBMON tun: DP OUT r%lx a%u r=%d cs0-6=%08x %08x %08x %08x %08x %08x %08x", (unsigned long)dev_route, da, rr, (unsigned)cs[0], (unsigned)cs[1], (unsigned)cs[2], (unsigned)cs[3],
		   (unsigned)cs[4], (unsigned)cs[5], (unsigned)cs[6]);
		*sl += (size_t)snprintf(sum + *sl, scap - *sl, " DP %s id=%u in=a%u out=%lx:a%u hpd=%u in_cs2=%08x (before %08x) out_cs2=%08x;", hpd ? "PASS" : "FAIL stage=hpd", id,
					ha, (unsigned long)dev_route, da, hpd, (unsigned)in2, (unsigned)in2_before, (unsigned)cs[2]);
		return;
	}
	if (kind == OBCM_TUN_USB3 && !r) {
		uint32_t h[5] = {0}, d[5] = {0}, ps2 = 0, mx = 0;
		u64 xh = 0, cfgb = 0, ph = 0;
		unsigned ccs = 0;
		int r1, r2;

		/* with the drd PIPE already on the tunnel (tb u3mux first, the macOS order): the SS root port, ceiling 2 s for a connection */
		if (!u3_regs(port_of_tun, &xh, &cfgb, &ph) && ((mx = t_read32(NULL, ph + 0x0c)) & 0x73u) == 0x21u)
			ps2 = u3_portsc_wait(xh, 2000000, &ccs);
		en_drain();
		r1 = en_adp_rd(0, ha, 0, 5, h);
		r2 = en_adp_rd(dev_route, da, 0, 5, d);
		tw("TBMON tun: USB3 h a%u r=%d cs0-4=%08x %08x %08x %08x %08x; d a%u r=%d cs0-4=%08x %08x %08x %08x %08x", ha, r1, (unsigned)h[0], (unsigned)h[1], (unsigned)h[2], (unsigned)h[3],
		   (unsigned)h[4], da, r2, (unsigned)d[0], (unsigned)d[1], (unsigned)d[2], (unsigned)d[3], (unsigned)d[4]);
		*sl += (size_t)snprintf(sum + *sl, scap - *sl, " USB3 PASS id=%u %s mux=%02x portsc2=%08x ccs=%u pls=%u speed=%u h_cs4=%08x d_cs4=%08x;", id, res, (unsigned)(mx & 0xff), (unsigned)ps2, ccs,
					(unsigned)((ps2 >> 5) & 0xf), (unsigned)((ps2 >> 10) & 0xf), (unsigned)h[4], (unsigned)d[4]);
		return;
	}
	*sl += (size_t)snprintf(sum + *sl, scap - *sl, " %s %s id=%u %s;", en_kind_name[kind], r ? "FAIL stage=enable" : "PASS", id, res);
}

/* the device-side source hop entry of a tunnel's last path (PCIe: the TS5 PCIe up adapter's Rx path entry), 2 dwords */
static int en_tun_src_hop(const struct obcm_tunnel *tn, uint32_t v[2])
{
	const struct obcm_hop *h = &tn->path[tn->npaths - 1].hop[0];

	v[0] = v[1] = 0;
	return obcm_cfg_read(&en_cfg, en_e->rt[h->router].route, OBCM_SPACE_PATH, h->in_adp, (uint16_t)(h->in_hop << 1), 2, v);
}

static void cmd_tun(unsigned port)
{
	unsigned mask = arg_mask ? arg_mask : 1, id;
	char sum[640];
	size_t sl = 0;

	if (!port_ok(port, "TUN"))
		return;
	reset_run();
	if (!en_valid[port - 2] || EN.c != &H5[port - 2] || !en_e) {
		tfinal("TBV TUN FAIL stage=state (tb enum %u first)", port);
		return;
	}
	set_step("tun");
	if (!en_t) {
		struct obcm_tun_opts o;

		memset(&o, 0, sizeof o);
		if (!(en_t = obcm_tun_create(en_e, &o))) {
			tfinal("TBV TUN FAIL stage=alloc");
			return;
		}
	}
	sum[0] = 0;
	en_drain();
	if (mask & 0x10) {
		unsigned n = 0;
		int first = 0;

		for (id = 0; id < OBCM_TUN_MAX; id++) {
			struct obcm_tunnel *tn = obcm_tun_get(en_t, id);
			char res[120];
			int r;

			uint32_t h0[2], h1[2];
			int r0, r1, kind;

			if (!tn || !tn->used)
				continue;
			kind = tn->kind & 3;
			r0 = en_tun_src_hop(tn, h0);
			if (mask & 0x20) { /* paths first, then the adapter disables */
				struct obcm_tunnel cp = *tn;

				r = obcm_tun_close(en_t, id);
				en_drain();
				r1 = en_tun_enable(&cp, 0, res, sizeof res);
				en_drain();
				r0 = en_tun_src_hop(&cp, h1);
				tw("TBMON tun: close %s id=%u paths r=%d src hop %08x %08x -> %08x %08x r=%d; disable r=%d %s", en_kind_name[kind], id, r, (unsigned)h0[0], (unsigned)h0[1], (unsigned)h1[0],
				   (unsigned)h1[1], r0, r1, res);
				if ((mask & 0x40) && !r0 && (h1[0] & OBCM_HOP_DW0_VALID)) { /* the source hop still valid: write it invalid with next HopID / out adapter kept */
					const struct obcm_hop *sh = &cp.path[cp.npaths - 1].hop[0];
					uint32_t w[2] = {h1[0] & ~OBCM_HOP_DW0_VALID, h1[1]};
					int rw = obcm_cfg_write(&en_cfg, en_e->rt[sh->router].route, OBCM_SPACE_PATH, sh->in_adp, (uint16_t)(sh->in_hop << 1), 2, w);

					en_drain();
					r0 = en_tun_src_hop(&cp, h1);
					tw("TBMON tun: src hop invalid write (next/out kept) r=%d -> %08x %08x r=%d", rw, (unsigned)h1[0], (unsigned)h1[1], r0);
				}
				if (r && !first)
					first = r;
				n++;
				continue;
			}
			r = en_tun_enable(tn, 0, res, sizeof res);
			en_drain();
			r1 = en_tun_src_hop(tn, h1);
			tw("TBMON tun: close %s id=%u disable r=%d %s src hop %08x %08x r=%d -> %08x %08x r=%d", en_kind_name[kind], id, r, res, (unsigned)h0[0], (unsigned)h0[1], r0, (unsigned)h1[0],
			   (unsigned)h1[1], r1);
			r = obcm_tun_close(en_t, id);
			if (r && !first)
				first = r;
			n++;
		}
		en_drain();
		tfinal("TBV TUN CLOSE %s closed=%u r=%d deact_readback=%u", first ? "FAIL" : "PASS", n, first, en_t->deact_readback);
		return;
	}
	port_of_tun = port;
	if (mask & 1)
		en_tun_one(OBCM_TUN_PCIE, 0x1, OBCM_ADP_PCIE_DOWN, OBCM_ADP_PCIE_UP, sum, &sl, sizeof sum);
	if (sl >= sizeof sum)
		sl = sizeof sum - 1;
	if (mask & 2)
		en_tun_one(OBCM_TUN_USB3, 0x1, OBCM_ADP_USB3_DOWN, OBCM_ADP_USB3_UP, sum, &sl, sizeof sum);
	if (sl >= sizeof sum)
		sl = sizeof sum - 1;
	if (mask & 4)
		en_tun_one(OBCM_TUN_DP, 0x301, OBCM_ADP_DP_IN, OBCM_ADP_DP_OUT, sum, &sl, sizeof sum);
	tfinal("TBV TUN%s plugs=%u notifs=%u", sum, EN.nplug, EN.nnotif);
}

/* ---- tb pcie <port> [flags]: the PCIe tunnel root apciec<port-1>, after `tb tun <port> 1` opened the PCIe tunnel. Kext order (private RE,
 * tbpcie design 5.3: AppleT6050PCIeC enablePortHardware, enableInterrupts, releaseResetFlow; port block offsets as openboot/src/pcie.c):
 * the node's power gates; port-config (reg[2]) apcie-config-tunables; 0x814 |= 1 (PERST off); 0x800 |= 1, wait 0x804 bit 0; 0x800 &= ~0x100;
 * atc-apcie-rc-tunables in the root port config space (ECAM bus 0; window INFERRED: 0x78 = Device Control of the cap at 0x70, 0x8bc = DBI
 * RO-write enable); intr2axi (reg[7]) 0x80 = 1; INTSTAT 0x100 = 0x80a8d000, mask clear 0x10c = 0x80a8d000; root port bus numbers 0/1/0x80;
 * 0x1088 = 0, wait 0x108c bit 0 clear; LTSSM 0x80 |= 1; link up = INTSTAT bit 12 or LINKSTS 0x208 bit 0, ceiling 1 s (kext ltssm-timeout
 * default 1000). Then ECAM config reads (bus 27:20, dev 19:15, fn 14:12): 1:0:0; bus numbers as macOS assigned them (1:0:0 -> 2..0x80,
 * 2:0:0 -> 4, 2:1:0 -> 3); 4:0:0 and 3:0:0 (ceiling 1 s each). No DART, MSI, bus master or BAR: config space only. Volatile.
 * flags: 1 = stop after the link and 1:0:0. ---- */
static uint64_t pc_base[2]; /* port-config of a root tb pcie started (tb off puts it back), 0 = none */
static uint64_t pc_ecam[2]; /* its config space (ECAM), for tb pcidev */

static uint64_t ecam_at(uint64_t ecam, unsigned bus, unsigned dev, unsigned fn)
{
	return ecam + ((uint64_t)bus << 20) + ((uint64_t)dev << 15) + ((uint64_t)fn << 12);
}

/* ADT tunable records {u32 offset, u32 size 4, u64 mask, u64 value}: v = (v & ~mask) | value */
static int pc_tunables(uint64_t base, int node, const char *prop, unsigned *n)
{
	u32 len = 0;
	const uint32_t *p = adt_getprop(adt, node, prop, &len);
	unsigned i;

	*n = 0;
	if (!p)
		return -1;
	for (i = 0; i + 6 <= len / 4; i += 6) {
		uint32_t v;

		if (p[i + 1] != 4 || p[i + 3] || p[i + 5])
			return -2;
		v = t_read32(NULL, base + p[i]);
		w32(base + p[i], (v & ~p[i + 2]) | p[i + 4]);
		(*n)++;
	}
	return T.fault ? -3 : 0;
}

/* config dword 0 of b:d:f until it is neither all-ones nor the retry value, ceiling 1 s */
static uint32_t ecam_id_wait(uint64_t ecam, unsigned bus, unsigned dev)
{
	u64 end = get_ticks() + mrs(CNTFRQ_EL0);
	uint32_t v;

	do {
		v = t_read32(NULL, ecam_at(ecam, bus, dev, 0));
		if (v != 0xffffffffu && v != 0xffff0001u && (v & 0xffff) != 0x0001u)
			break;
		udelay(1000); /* poll interval of a bounded wait (ceiling `end`) */
	} while (get_ticks() < end && !T.fault);
	return v;
}

static void cmd_pcie(unsigned port)
{
	char path[24];
	int pathv[8], node, r, r2;
	u64 ecam = 0, pc = 0, i2a = 0, end;
	const uint32_t *g;
	unsigned ng = 0, k, nt1 = 0, nt2 = 0, flags = arg_mask, up = 0;
	uint32_t ps = 0, v = 0, is = 0, ls = 0, rp, id1, id2[5], id3, id4, c3, c4;

	if (!port_ok(port, "PCIE"))
		return;
	reset_run();
	set_step("pcie");
	snprintf(path, sizeof path, "/arm-io/apciec%u", port - 1);
	node = adt_path_offset_trace(adt, path, pathv);
	if (node < 0 || adt_get_reg(adt, pathv, "reg", 0, &ecam, NULL) || adt_get_reg(adt, pathv, "reg", 2, &pc, NULL) || adt_get_reg(adt, pathv, "reg", 7, &i2a, NULL)) {
		tfinal("TBV PCIE FAIL stage=adt node=%d", node);
		return;
	}
	if ((r = w_init())) {
		tfinal("TBV PCIE FAIL stage=init why=%s", init_why(r));
		return;
	}
	if (node_gates(path, &g, &ng, NULL)) {
		tfinal("TBV PCIE FAIL stage=gates");
		return;
	}
	for (k = 0; k < ng && k < 4; k++)
		if ((r = power_gate(port, (uint16_t)g[k], &ps))) {
			tfinal("TBV PCIE FAIL stage=power gate=%s(%u) r=%d ps=0x%08x (tb off %u)", dev_name((uint16_t)g[k]), (unsigned)g[k], r, (unsigned)ps, port);
			return;
		}
	set_step("pcie");
	tw("TBMON pcie: ecam=0x%lx pc=0x%lx i2a=0x%lx 80=%08x 100=%08x 208=%08x 800=%08x 804=%08x 814=%08x 1088=%08x 108c=%08x", (unsigned long)ecam, (unsigned long)pc, (unsigned long)i2a,
	   (unsigned)t_read32(NULL, pc + 0x80), (unsigned)t_read32(NULL, pc + 0x100), (unsigned)t_read32(NULL, pc + 0x208), (unsigned)t_read32(NULL, pc + 0x800), (unsigned)t_read32(NULL, pc + 0x804),
	   (unsigned)t_read32(NULL, pc + 0x814), (unsigned)t_read32(NULL, pc + 0x1088), (unsigned)t_read32(NULL, pc + 0x108c));
	pc_base[port - 2] = pc;
	pc_ecam[port - 2] = ecam;
	r = pc_tunables(pc, node, "apcie-config-tunables", &nt1);
	w32(pc + 0x814, t_read32(NULL, pc + 0x814) | 1u);
	w32(pc + 0x800, t_read32(NULL, pc + 0x800) | 1u);
	end = get_ticks() + mrs(CNTFRQ_EL0) / 10;
	while (!((v = t_read32(NULL, pc + 0x804)) & 1u) && get_ticks() < end && !T.fault)
		;
	if (!(v & 1u) || T.fault) {
		tfinal("TBV PCIE FAIL stage=port-enable 804=%08x tun=%d/%u fault=0x%lx (tb off %u)", (unsigned)v, r, nt1, (unsigned long)T.fault, port);
		return;
	}
	w32(pc + 0x800, t_read32(NULL, pc + 0x800) & ~0x100u);
	rp = t_read32(NULL, ecam);
	r2 = pc_tunables(ecam, node, "atc-apcie-rc-tunables", &nt2);
	if (!(flags & 2u)) /* flag 2: the INTR2AXI enable is left to TB_RC (tb tdart 2 6), after the DART as the plan wants */
		w32(i2a + 0x80, 1);
	w32(pc + 0x100, 0x80a8d000u);
	w32(pc + 0x10c, 0x80a8d000u);
	w32(ecam + 0x18, 0x00800100u); /* primary 0, secondary 1, subordinate 0x80 */
	w32(pc + 0x1088, 0);
	end = get_ticks() + mrs(CNTFRQ_EL0) / 10;
	while (((v = t_read32(NULL, pc + 0x108c)) & 1u) && get_ticks() < end && !T.fault)
		;
	tw("TBMON pcie: rp=%08x tun=%d/%u rc=%d/%u 18=%08x 108c=%08x 804=%08x t=%luus", (unsigned)rp, r, nt1, r2, nt2, (unsigned)t_read32(NULL, ecam + 0x18), (unsigned)v,
	   (unsigned)t_read32(NULL, pc + 0x804), step_us());
	if ((v & 1u) || T.fault) {
		tfinal("TBV PCIE FAIL stage=reset-release 108c=%08x fault=0x%lx (tb off %u)", (unsigned)v, (unsigned long)T.fault, port);
		return;
	}
	w32(pc + 0x80, t_read32(NULL, pc + 0x80) | 1u);
	end = get_ticks() + mrs(CNTFRQ_EL0);
	do {
		is = t_read32(NULL, pc + 0x100);
		ls = t_read32(NULL, pc + 0x208);
		if ((is & 0x1000u) || (ls & 1u)) {
			up = 1;
			break;
		}
		udelay(100); /* poll interval of a bounded wait (ceiling `end`) */
	} while (get_ticks() < end && !T.fault);
	tw("TBMON pcie: link up=%u 100=%08x 208=%08x 80=%08x lnk=%08x t=%luus", up, (unsigned)is, (unsigned)ls, (unsigned)t_read32(NULL, pc + 0x80), (unsigned)t_read32(NULL, ecam + 0x80), step_us());
	if (!up) {
		tfinal("TBV PCIE FAIL stage=link 100=%08x 208=%08x rp=%08x (tb off %u)", (unsigned)is, (unsigned)ls, (unsigned)rp, port);
		return;
	}
	id1 = ecam_id_wait(ecam, 1, 0);
	if ((flags & 1) || id1 == 0xffffffffu || T.fault) {
		tfinal("TBV PCIE %s link=up 0:0:0=%04x:%04x 1:0:0=%04x:%04x t=%luus (tb off %u)", id1 == 0xffffffffu || T.fault ? "FAIL stage=bus1" : "PASS", (unsigned)(rp & 0xffff), (unsigned)(rp >> 16),
		       (unsigned)(id1 & 0xffff), (unsigned)(id1 >> 16), step_us(), port);
		return;
	}
	w32(ecam_at(ecam, 1, 0, 0) + 0x18, 0x00800201u); /* dock upstream port: primary 1, secondary 2, subordinate 0x80 */
	for (k = 0; k < 5; k++)
		id2[k] = t_read32(NULL, ecam_at(ecam, 2, k, 0));
	w32(ecam_at(ecam, 2, 0, 0) + 0x18, 0x00040402u); /* DSP 2:0:0 -> bus 4 (xHCI in macOS) */
	w32(ecam_at(ecam, 2, 1, 0) + 0x18, 0x00030302u); /* DSP 2:1:0 -> bus 3 (NIC in macOS) */
	id4 = ecam_id_wait(ecam, 4, 0);
	id3 = ecam_id_wait(ecam, 3, 0);
	c4 = t_read32(NULL, ecam_at(ecam, 4, 0, 0) + 8);
	c3 = t_read32(NULL, ecam_at(ecam, 3, 0, 0) + 8);
	tw("TBMON pcie: bus2 %08x %08x %08x %08x %08x 4:0:0=%08x cls=%08x 3:0:0=%08x cls=%08x t=%luus", (unsigned)id2[0], (unsigned)id2[1], (unsigned)id2[2], (unsigned)id2[3], (unsigned)id2[4],
	   (unsigned)id4, (unsigned)c4, (unsigned)id3, (unsigned)c3, step_us());
	tfinal("TBV PCIE %s link=up 0:0:0=%04x:%04x 1:0:0=%04x:%04x 4:0:0=%04x:%04x 3:0:0=%04x:%04x fault=0x%lx (tb off %u)", id4 == 0x21421b21u && id3 == 0x04c01d6au ? "PASS" : "FAIL stage=endpoints",
	       (unsigned)(rp & 0xffff), (unsigned)(rp >> 16), (unsigned)(id1 & 0xffff), (unsigned)(id1 >> 16), (unsigned)(id4 & 0xffff), (unsigned)(id4 >> 16), (unsigned)(id3 & 0xffff),
	       (unsigned)(id3 >> 16), (unsigned long)T.fault, port);
}

/* ---- tb pcidev <port> [flags]: the two dock endpoints behind the tunnel root, usable from the CPU, after `tb pcie <port>` PASS (bus
 * numbers set: 4:0:0 xHCI behind 2:0:0, 3:0:0 NIC behind 2:1:0). Steps: size the endpoint BARs; assign them in the root's 32-bit
 * non-prefetchable aperture (ADT apciec<n> `ranges`, 7 cells: space, PCI u64, CPU u64, size u64), largest first, each device in its own
 * 1 MiB-aligned window (gives the addresses macOS gave: xHCI BAR0 0x00100000; NIC 0x00400000 / 0x00800000 / 0x00880000, h0 capture);
 * bridge memory windows (root port, dock USP, the two DSPs), prefetchable windows closed; DART as the kext does it at publish time
 * (h0 log-pcie: RID 0x0400 -> SID 1, RID 0x0300 -> SID 2): RID-to-SID entry 0x828 + 4 * sid = rid | sid << 16 | valid (layout private
 * RE, tbpcie design H7; index = sid INFERRED), and on dart-apciec<n> SIDs 1 and 2 a table with one 16 KiB page at IOVA = ADT vm-base
 * (h5's table builder and stream enable); Command MSE | BME on the bridges and endpoints (no MSI enable, no interrupt). Then reads:
 * xHCI capability registers (xHCI spec: CAPLENGTH, HCIVERSION, HCSPARAMS1/2, HCCPARAMS1, USBSTS, PORTSC); NIC BAR0 MIF ID 0x1c and the
 * firmware-out shared buffer 0x13000 (transaction id) / 0x13004 bundle / 0x13008 MAC / 0x1300c PHY version (u8 major, u8 minor,
 * u16 build; Linux atlantic hw_atl2: HW_ATL_GLB_MIF_ID_ADR, HW_ATL2_MIF_SHARED_BUFFER_OUT_ADR, struct fw_interface_out); the MSI (5) and
 * MSI-X (0x11) capabilities of both. flags: 1 = no DART (BARs and reads only). A second call with the DART finds its own TTBR valid and
 * refuses the DART step (tb off first). Volatile; tb off clears the entries and the streams before the root port reset. ---- */
#define PD_NBAR 6u
#define PD_MB 0x100000ULL
#define D_DIS 0xc20u
struct pd_bar {
	uint8_t off, is64;
	uint64_t size, pci;
};
#define PD_DMA_SZ 0x40000u /* tb pcidev DMA area: 16 pages of 16 KiB at IOVA vm-base, for tb dxhci (DCBAA, rings, scratchpad) */
static struct pdctx {
	unsigned sids; /* bit n: SID n programmed */
	uint64_t dart, pc;
	void *tbl[3], *data;
	uint64_t iova;   /* IOVA of data */
	uint64_t xh, nh; /* CPU addresses of the xHCI BAR0 and the NIC BAR0 (set by tb pcidev) */
	int xrun;        /* tb dxhci started the xHCI: tb off halts and resets it first */
	int nsaved;      /* tb dnic wrote the NIC request words: tb off puts nctl / nopt back */
	uint32_t nctl, nopt;
} PD[2];

static int pd_window(int node, uint64_t *pci, uint64_t *cpu, uint64_t *size)
{
	u32 len = 0;
	const uint32_t *p = adt_getprop(adt, node, "ranges", &len);
	unsigned i;

	for (i = 0; p && i + 7 <= len / 4; i += 7)
		if ((p[i] & 0x43000000u) == 0x02000000u) { /* 32-bit memory, not prefetchable */
			*pci = p[i + 1] | (uint64_t)p[i + 2] << 32;
			*cpu = p[i + 3] | (uint64_t)p[i + 4] << 32;
			*size = p[i + 5] | (uint64_t)p[i + 6] << 32;
			return 0;
		}
	return -1;
}

/* sizes the memory BARs of a type 0 function (Command is 0: memory decode off while sizing); returns the count */
static unsigned pd_size(uint64_t cfg, struct pd_bar *b)
{
	unsigned n = 0, off;

	for (off = 0x10; off <= 0x24 && n < PD_NBAR; off += 4) {
		uint32_t o = t_read32(NULL, cfg + off), lo, hi = 0xffffffffu, ohi;
		uint64_t m;
		int is64;

		if (o & 1)
			continue; /* I/O BAR: no I/O window, left unassigned */
		is64 = ((o >> 1) & 3) == 2;
		w32(cfg + off, 0xffffffffu);
		lo = t_read32(NULL, cfg + off);
		w32(cfg + off, o);
		if (is64 && off < 0x24) {
			ohi = t_read32(NULL, cfg + off + 4);
			w32(cfg + off + 4, 0xffffffffu);
			hi = t_read32(NULL, cfg + off + 4);
			w32(cfg + off + 4, ohi);
		}
		m = (uint64_t)hi << 32 | (lo & ~0xfu);
		if (lo & ~0xfu) {
			b[n].off = (uint8_t)off;
			b[n].is64 = (uint8_t)is64;
			b[n].size = ~m + 1;
			b[n].pci = 0;
			n++;
		}
		if (is64)
			off += 4;
	}
	return n;
}

/* assigns the BARs largest first from *cur (bus address), below lim; returns 0 when every BAR reads back its address */
static int pd_assign(uint64_t cfg, struct pd_bar *b, unsigned n, uint64_t *cur, uint64_t lim)
{
	unsigned done[PD_NBAR] = {0}, k, i;

	for (k = 0; k < n; k++) {
		unsigned big = n;
		uint64_t a;

		for (i = 0; i < n; i++)
			if (!done[i] && (big == n || b[i].size > b[big].size))
				big = i;
		done[big] = 1;
		a = (*cur + b[big].size - 1) & ~(b[big].size - 1);
		if (a + b[big].size > lim || b[big].size < 16)
			return -1;
		w32(cfg + b[big].off, (uint32_t)a);
		if (b[big].is64)
			w32(cfg + b[big].off + 4, (uint32_t)(a >> 32));
		if ((t_read32(NULL, cfg + b[big].off) & ~0xfu) != (uint32_t)a)
			return -2;
		b[big].pci = a;
		*cur = a + b[big].size;
	}
	return T.fault ? -3 : 0;
}

/* memory window [base, limit] of a type 1 function; prefetchable window closed */
static void pd_bridge(uint64_t cfg, uint64_t base, uint64_t limit)
{
	w32(cfg + 0x20, (uint32_t)(((limit >> 16) & 0xfff0u) << 16 | ((base >> 16) & 0xfff0u)));
	w32(cfg + 0x24, 0x0000fff0u);
	w32(cfg + 0x28, 0);
	w32(cfg + 0x2c, 0);
}

static void pd_cmd(uint64_t cfg)
{
	w32(cfg + 4, (t_read32(NULL, cfg + 4) & 0xffffu) | 0x6u); /* memory space, bus master; status half written 0 (RW1C) */
}

/* MSI / MSI-X capability: offset and Message Control (0 = absent) */
static void pd_caps(uint64_t cfg, unsigned *msi, uint32_t *msic, unsigned *msix, uint32_t *msixc)
{
	unsigned ptr, k;

	*msi = *msix = 0;
	*msic = *msixc = 0;
	if (!(t_read32(NULL, cfg + 4) & (1u << 20)))
		return;
	ptr = t_read32(NULL, cfg + 0x34) & 0xfcu;
	for (k = 0; ptr >= 0x40 && k < 48 && !T.fault; k++) {
		uint32_t v = t_read32(NULL, cfg + ptr);

		if ((v & 0xff) == 0x05) {
			*msi = ptr;
			*msic = v >> 16;
		} else if ((v & 0xff) == 0x11) {
			*msix = ptr;
			*msixc = v >> 16;
		}
		ptr = (v >> 8) & 0xfcu;
	}
}

/* the DART of the root: SIDs 1 (xHCI) and 2 (NIC), entries in the port's RID-to-SID table. 0 or a negative code. */
static int pd_dart(unsigned port, uint64_t pc)
{
	struct pdctx *c = &PD[port - 2];
	char path[32];
	int pathv[8], node, r;
	u32 len = 0;
	const uint32_t *vb;
	uint64_t iova;
	unsigned i;

	snprintf(path, sizeof path, "/arm-io/dart-apciec%u", port - 1);
	node = adt_path_offset_trace(adt, path, pathv);
	vb = node < 0 ? NULL : adt_getprop(adt, node, "vm-base", &len);
	if (node < 0 || adt_get_reg(adt, pathv, "reg", 0, &c->dart, NULL) || !vb || len < 8)
		return -10;
	iova = vb[0] | (uint64_t)vb[1] << 32;
	tw("TBMON pcidev: dart p3=%08x p4=%08x prot=%08x ens=%08x tcr0=%08x ttbr0=%08x err=%08x/%08x r2s0..3=%08x %08x %08x %08x iova=0x%lx", (unsigned)t_read32(NULL, c->dart + 0x8),
	   (unsigned)t_read32(NULL, c->dart + 0xc), (unsigned)t_read32(NULL, c->dart + D_PROT), (unsigned)t_read32(NULL, c->dart + D_ENS), (unsigned)t_read32(NULL, c->dart + D_TCR),
	   (unsigned)t_read32(NULL, c->dart + D_TTBR), (unsigned)t_read32(NULL, c->dart + D_ERR), (unsigned)t_read32(NULL, c->dart + 0x100), (unsigned)t_read32(NULL, pc + 0x828),
	   (unsigned)t_read32(NULL, pc + 0x82c), (unsigned)t_read32(NULL, pc + 0x830), (unsigned)t_read32(NULL, pc + 0x834), (unsigned long)iova);
	if (T.fault)
		return -11;
	if (t_read32(NULL, c->dart + D_PROT) & 1)
		return -12; /* locked: nothing written */
	for (i = 0; i < 3; i++) {
		c->tbl[i] = memalign(H5_SZ, H5_SZ);
		if (c->tbl[i])
			memset(c->tbl[i], 0, H5_SZ);
	}
	c->data = memalign(H5_SZ, PD_DMA_SZ);
	if (!c->tbl[0] || !c->tbl[1] || !c->tbl[2] || !c->data)
		return -13;
	if (((iova >> 14) & 0x7ff) + PD_DMA_SZ / H5_SZ > 0x800)
		return -15; /* the area must sit in one last-level table */
	memset(c->data, 0, PD_DMA_SZ);
	c->iova = iova;
	((uint64_t *)c->tbl[0])[(iova >> 36) & 0x7ff] = d_tbl((uint64_t)c->tbl[1]);
	((uint64_t *)c->tbl[1])[(iova >> 25) & 0x7ff] = d_tbl((uint64_t)c->tbl[2]);
	for (i = 0; i < PD_DMA_SZ / H5_SZ; i++)
		((uint64_t *)c->tbl[2])[((iova >> 14) & 0x7ff) + i] = d_leaf((uint64_t)c->data + (uint64_t)i * H5_SZ);
	for (i = 0; i < 3; i++)
		dc_civac_range(c->tbl[i], H5_SZ);
	dc_civac_range(c->data, PD_DMA_SZ);
	c->pc = pc;
	for (i = 1; i <= 2; i++) {
		if ((r = dart_sid_on(c->dart, i, (uint64_t)c->tbl[0], i == 1 ? "xhci" : "nic")))
			return r - 20 * (int)i;
		c->sids |= 1u << i;
		w32(pc + 0x828 + 4 * i, (i == 1 ? 0x0400u : 0x0300u) | i << 16 | 0x80000000u);
	}
	return T.fault ? -14 : 0;
}

static void pd_dev_down(struct pdctx *c);

/* tb off: entries and streams of tb pcidev off, before the root port goes back to reset */
static void pd_down(unsigned port)
{
	struct pdctx *c = &PD[port - 2];
	unsigned i;

	pd_dev_down(c);
	for (i = 1; i <= 2; i++)
		if (c->sids & (1u << i)) {
			w32(c->pc + 0x828 + 4 * i, 0);
			w32(c->dart + D_DIS, 1u << i);
			dart_sid_off(c->dart, i);
		}
	if (c->sids)
		tw("TBMON off: pcidev sids=0x%x off ens=%08x r2s1=%08x r2s2=%08x fault=0x%lx", c->sids, (unsigned)t_read32(NULL, c->dart + D_ENS), (unsigned)t_read32(NULL, c->pc + 0x82c),
		   (unsigned)t_read32(NULL, c->pc + 0x830), (unsigned long)T.fault);
	c->sids = 0;
	for (i = 0; i < 3; i++) {
		free(c->tbl[i]);
		c->tbl[i] = NULL;
	}
	free(c->data);
	c->data = NULL;
	c->xh = c->nh = 0;
}

static void cmd_pcidev(unsigned port)
{
	char path[24];
	int pathv[8], node, rx, rn, rd = 0;
	uint64_t ecam, pc, wpci = 0, wcpu = 0, wsz = 0, cur, x0, x1, n0, n1, xc, nc;
	uint64_t xh = 0, nh = 0, dsp0, dsp1, usp;
	struct pd_bar bx[PD_NBAR], bn[PD_NBAR];
	unsigned nx, nn, k, xmsi, xmsix, nmsi, nmsix, ports = 0, cl = 0;
	uint32_t idx, idn, xmc, xmxc, nmc, nmxc, r0 = 0, hcs1 = 0, hcs2 = 0, hcc1 = 0, sts = 0, psc[4] = {0}, mif = 0, tid = 0, bund = 0, mac = 0, phy = 0, fin = 0;

	if (!port_ok(port, "PCIDEV"))
		return;
	reset_run();
	set_step("pcidev");
	ecam = pc_ecam[port - 2];
	pc = pc_base[port - 2];
	snprintf(path, sizeof path, "/arm-io/apciec%u", port - 1);
	node = adt_path_offset_trace(adt, path, pathv);
	if (!pc || !ecam || node < 0 || pd_window(node, &wpci, &wcpu, &wsz)) {
		tfinal("TBV PCIDEV FAIL stage=state pc=0x%lx ecam=0x%lx node=%d win=0x%lx (run tb pcie %u first)", (unsigned long)pc, (unsigned long)ecam, node, (unsigned long)wsz, port);
		return;
	}
	usp = ecam_at(ecam, 1, 0, 0);
	dsp0 = ecam_at(ecam, 2, 0, 0);
	dsp1 = ecam_at(ecam, 2, 1, 0);
	xc = ecam_at(ecam, 4, 0, 0);
	nc = ecam_at(ecam, 3, 0, 0);
	idx = t_read32(NULL, xc);
	idn = t_read32(NULL, nc);
	if (idx != 0x21421b21u || idn != 0x04c01d6au || T.fault) {
		tfinal("TBV PCIDEV FAIL stage=ids 4:0:0=%08x 3:0:0=%08x fault=0x%lx", (unsigned)idx, (unsigned)idn, (unsigned long)T.fault);
		return;
	}
	nx = pd_size(xc, bx);
	nn = pd_size(nc, bn);
	cur = wpci;
	x0 = cur;
	rx = pd_assign(xc, bx, nx, &cur, wpci + wsz);
	x1 = ((cur + PD_MB - 1) & ~(PD_MB - 1)) - 1;
	cur = n0 = x1 + 1;
	rn = pd_assign(nc, bn, nn, &cur, wpci + wsz);
	n1 = ((cur + PD_MB - 1) & ~(PD_MB - 1)) - 1;
	tw("TBMON pcidev: win pci=0x%lx cpu=0x%lx sz=0x%lx | 4:0:0 r=%d n=%u %02x:%lx@%lx %02x:%lx@%lx | 3:0:0 r=%d n=%u %02x:%lx@%lx %02x:%lx@%lx %02x:%lx@%lx", (unsigned long)wpci,
	   (unsigned long)wcpu, (unsigned long)wsz, rx, nx, bx[0].off, (unsigned long)bx[0].size, (unsigned long)bx[0].pci, nx > 1 ? bx[1].off : 0, nx > 1 ? (unsigned long)bx[1].size : 0,
	   nx > 1 ? (unsigned long)bx[1].pci : 0, rn, nn, bn[0].off, (unsigned long)bn[0].size, (unsigned long)bn[0].pci, nn > 1 ? bn[1].off : 0, nn > 1 ? (unsigned long)bn[1].size : 0,
	   nn > 1 ? (unsigned long)bn[1].pci : 0, nn > 2 ? bn[2].off : 0, nn > 2 ? (unsigned long)bn[2].size : 0, nn > 2 ? (unsigned long)bn[2].pci : 0);
	if (rx || rn || !nx || !nn || T.fault) {
		tfinal("TBV PCIDEV FAIL stage=bars rx=%d rn=%d nx=%u nn=%u fault=0x%lx (tb off %u)", rx, rn, nx, nn, (unsigned long)T.fault, port);
		return;
	}
	pd_bridge(ecam, x0, n1);
	pd_bridge(usp, x0, n1);
	pd_bridge(dsp0, x0, x1);
	pd_bridge(dsp1, n0, n1);
	if (!(arg_mask & 1))
		rd = pd_dart(port, pc);
	pd_cmd(ecam);
	pd_cmd(usp);
	pd_cmd(dsp0);
	pd_cmd(dsp1);
	pd_cmd(xc);
	pd_cmd(nc);
	tw("TBMON pcidev: windows 0:0:0=%08x 1:0:0=%08x 2:0:0=%08x 2:1:0=%08x cmd %04x %04x %04x %04x %04x %04x dart=%s r=%d fault=0x%lx", (unsigned)t_read32(NULL, ecam + 0x20),
	   (unsigned)t_read32(NULL, usp + 0x20), (unsigned)t_read32(NULL, dsp0 + 0x20), (unsigned)t_read32(NULL, dsp1 + 0x20), (unsigned)(t_read32(NULL, ecam + 4) & 0xffff),
	   (unsigned)(t_read32(NULL, usp + 4) & 0xffff), (unsigned)(t_read32(NULL, dsp0 + 4) & 0xffff), (unsigned)(t_read32(NULL, dsp1 + 4) & 0xffff), (unsigned)(t_read32(NULL, xc + 4) & 0xffff),
	   (unsigned)(t_read32(NULL, nc + 4) & 0xffff), (arg_mask & 1) ? "skip" : rd ? "fail" : "ok", rd, (unsigned long)T.fault);
	pd_caps(xc, &xmsi, &xmc, &xmsix, &xmxc);
	pd_caps(nc, &nmsi, &nmc, &nmsix, &nmxc);
	for (k = 0; k < nx; k++)
		if (bx[k].off == 0x10)
			xh = wcpu + (bx[k].pci - wpci);
	for (k = 0; k < nn; k++)
		if (bn[k].off == 0x10)
			nh = wcpu + (bn[k].pci - wpci);
	PD[port - 2].xh = xh;
	PD[port - 2].nh = nh;
	if (xh && !T.fault) {
		set_step("pcidev-xhci");
		r0 = t_read32(NULL, xh);
		hcs1 = t_read32(NULL, xh + 4);
		hcs2 = t_read32(NULL, xh + 8);
		hcc1 = t_read32(NULL, xh + 0x10);
		cl = r0 & 0xff;
		ports = hcs1 >> 24;
		if (cl >= 0x20 && cl < 0x100 && !T.fault) {
			sts = t_read32(NULL, xh + cl + 4);
			for (k = 0; k < 4 && k < ports; k++)
				psc[k] = t_read32(NULL, xh + cl + 0x400 + 0x10 * k);
		}
		tw("TBMON pcidev: xhci cap0=%08x hcs1=%08x hcs2=%08x dboff=%08x rtsoff=%08x usbcmd=%08x portsc %08x %08x %08x %08x", (unsigned)r0, (unsigned)hcs1, (unsigned)hcs2,
		   (unsigned)t_read32(NULL, xh + 0x14), (unsigned)t_read32(NULL, xh + 0x18), cl >= 0x20 && cl < 0x100 ? (unsigned)t_read32(NULL, xh + cl) : 0u, (unsigned)psc[0], (unsigned)psc[1],
		   (unsigned)psc[2], (unsigned)psc[3]);
	}
	tfinal("TBV PCIDEV XHCI %s bar0=0x%lx/0x%lx caplen=0x%02x hciver=%04x ports=%u slots=%u intrs=%u hcc1=%08x usbsts=%08x msi=%02x/%04x msix=%02x/%04x fault=0x%lx",
	       cl >= 0x20 && cl < 0x100 && (r0 >> 16) >= 0x0090 && (r0 >> 16) < 0x0200 && ports && !T.fault ? "PASS" : "FAIL", (unsigned long)xh, nx ? (unsigned long)bx[0].size : 0, cl,
	       (unsigned)(r0 >> 16), ports, (unsigned)(hcs1 & 0xff), (unsigned)((hcs1 >> 8) & 0x7ff), (unsigned)hcc1, (unsigned)sts, xmsi, (unsigned)xmc, xmsix, (unsigned)xmxc,
	       (unsigned long)T.fault);
	if (nh && !T.fault) {
		set_step("pcidev-nic");
		mif = t_read32(NULL, nh + 0x1c);
		fin = t_read32(NULL, nh + 0xe04);
		tid = t_read32(NULL, nh + 0x13000);
		bund = t_read32(NULL, nh + 0x13004);
		mac = t_read32(NULL, nh + 0x13008);
		phy = t_read32(NULL, nh + 0x1300c);
	}
	tfinal("TBV PCIDEV NIC %s bar0=0x%lx mif=%08x fw=%u.%u.%u mac=%u.%u.%u phy=%u.%u.%u raw=%08x tid=%08x mcpfin=%08x msi=%02x/%04x msix=%02x/%04x fault=0x%lx",
	       nh && bund && bund != 0xffffffffu && mif != 0xffffffffu && !T.fault ? "PASS" : "FAIL", (unsigned long)nh, (unsigned)mif, (unsigned)(bund & 0xff), (unsigned)((bund >> 8) & 0xff),
	       (unsigned)(bund >> 16), (unsigned)(mac & 0xff), (unsigned)((mac >> 8) & 0xff), (unsigned)(mac >> 16), (unsigned)(phy & 0xff), (unsigned)((phy >> 8) & 0xff), (unsigned)(phy >> 16),
	       (unsigned)bund, (unsigned)tid, (unsigned)fin, nmsi, (unsigned)nmc, nmsix, (unsigned)nmxc, (unsigned long)T.fault);
}

/* ---- tb dxhci <port> [flags] and tb dnic <port> [flags]: the two dock endpoints driven, after `tb pcidev <port>` PASS with its DART.
 * dxhci (ASMedia 1b21:2142; xHCI spec 1.1 sections 4.2, 4.19.5, 5.4, 5.5, 6.4, 6.5): halt if running; HCRST, then CNR clear; CONFIG
 * MaxSlotsEn 8; DCBAA with the scratchpad array in entry 0 (HCSPARAMS2 count, PAGESIZE buffers); command ring with RCS 1; one ERST segment
 * of 64 TRBs on interrupter 0; IMAN IE and USBCMD INTE stay 0 (no MSI, no interrupt: polled); RS; a No-Op command (TRB type 23) and its
 * Command Completion Event (type 33). Then the ports: a USB2 port (Supported Protocol capability, major 2) with a device and PED clear
 * gets a port reset (PR, then PRC); the wait ends when every port is enabled or at the 1 s ceiling. Speed = PORTSC bits 13:10 (default
 * PSI: 1 FS, 2 LS, 3 HS, 4 SS, 5 SSP). Every structure is in the tb pcidev DMA area (16 pages at IOVA vm-base on SIDs 1 and 2), cleaned to
 * memory before the controller reads it, invalidated before the CPU reads an event. flags: 1 = no port reset. tb off halts and resets the
 * controller before the DART goes.
 * dnic (AQC113 1d6a:04c0; Linux atlantic hw_atl2: hw_atl2_utils.h struct fw_interface_in / fw_interface_out, hw_atl2_utils_fw.c
 * aq_a2_fw_init / aq_a2_fw_set_link_speed / aq_a2_fw_update_link_status, hw_atl2_llh_internal.h boot reg 0x3040): reads the firmware status
 * (version under the transaction-counter rule, link_status out 0x14, mac / phy health out 0x610 / 0x620, device / partner link caps out
 * 0x648 / 0x660); then the Linux bring-up requests: link_control.mode = ACTIVE (in 0x10), link_options link_up and every full-duplex rate
 * (in 0x18), host_finished 0xe00 = 1, mcp_finished 0xe04 bit 0 clear; then waits for the PHY version and a link rate. The wait ceiling is
 * 3.5 s, below the monitor's 5 s main-core heartbeat (HW tb5-w8i-1: PHY version 1.4 s, 10G link 6.7 s after the requests), so a second call
 * with flags 2 waits on. flags: 1 = read only; 2 = no requests, wait only. tb off writes the two request words back as found. No DMA, no
 * MSI. ---- */
#define DX_DCBAA 0x0u
#define DX_ERST 0x400u
#define DX_SPA 0x800u
#define DX_CMD 0x1000u
#define DX_EVT 0x2000u
#define DX_NEVT 64u
#define DX_SPB 0x4000u
#define DX_SLOTS 8u
#define DX_NEUTRAL 0x4e00ffe9u /* PORTSC bits written back unchanged: RO | RWS (Linux xhci PORT_RO | PORT_RWS); the RW1C change bits and PED are 0 */

/* silent poll: 0 when (v & mask) == want before the ceiling */
static int pq_poll(uint64_t a, uint32_t mask, uint32_t want, uint32_t us, uint32_t *val, unsigned long *took)
{
	u64 t0 = get_ticks(), end = t0 + (u64)us * mrs(CNTFRQ_EL0) / 1000000u + 1;
	uint32_t v = 0;
	int r = -1;

	for (;;) {
		v = t_read32(NULL, a);
		if (T.fault)
			break;
		if ((v & mask) == want) {
			r = 0;
			break;
		}
		if (get_ticks() >= end)
			break;
	}
	if (val)
		*val = v;
	if (took)
		*took = (unsigned long)ticks_to_usecs(get_ticks() - t0);
	return r;
}

static void w64(uint64_t a, uint64_t v)
{
	w32(a, (uint32_t)v);
	w32(a + 4, (uint32_t)(v >> 32));
}

static unsigned long us_since(u64 t0)
{
	return (unsigned long)ticks_to_usecs(get_ticks() - t0);
}

struct dxev {
	unsigned idx, ccs, n, nlog;
	uint64_t iova;
	uint32_t *ring;
	char log[96];
};

/* takes every event the controller has posted; returns the completion code of the Command Completion Event for `want`, or -1 */
static int dx_drain(struct dxev *e, uint64_t ir, uint64_t want)
{
	int cc = -1;

	while (!T.fault) {
		uint32_t *t = e->ring + 4 * e->idx, d0, d1, d2, d3;
		unsigned type;

		dc_civac_range(t, 16);
		sysop("dsb sy");
		d3 = ((volatile uint32_t *)t)[3];
		if ((d3 & 1u) != e->ccs)
			break;
		d0 = ((volatile uint32_t *)t)[0];
		d1 = ((volatile uint32_t *)t)[1];
		d2 = ((volatile uint32_t *)t)[2];
		type = (d3 >> 10) & 0x3fu;
		if (type == 33 && ((uint64_t)d1 << 32 | (d0 & ~0xfu)) == want)
			cc = (int)(d2 >> 24);
		if (e->nlog + 12 < sizeof e->log)
			e->nlog += (unsigned)snprintf(e->log + e->nlog, sizeof e->log - e->nlog, " %u/%u", type, type == 34 ? (unsigned)(d0 >> 24) : (unsigned)(d2 >> 24));
		e->n++;
		if (++e->idx == DX_NEVT) {
			e->idx = 0;
			e->ccs ^= 1u;
		}
		w64(ir + 0x18, (e->iova + 16u * e->idx) | 8u); /* ERDP; EHB is write-1-to-clear */
	}
	return cc;
}

static const char *dx_speed(uint32_t psc)
{
	static const char *const nm[] = {"?", "FS", "LS", "HS", "SS", "SSP"};
	unsigned s = (psc >> 10) & 0xfu;

	if (!(psc & 1u))
		return "none";
	return s < 6 ? nm[s] : "s?";
}

static void cmd_dxhci(unsigned port)
{
	struct pdctx *c = &PD[port - 2];
	struct dxev e;
	uint64_t xh = c->xh, op, ir, db, b;
	uint8_t *m;
	uint32_t cap0, hcs1, hcs2, hcc1, dboff, rts, ps, v = 0, sts = 0, psc[8] = {0}, u2 = 0, u3 = 0, legsup = 0, rst = 0, enabled;
	unsigned cl, np, nsp, k, x, pg;
	unsigned long t_rst = 0, t_cnr = 0, t_run = 0, t_noop = 0, t_ports = 0;
	u64 t0;
	int r, cc = -1;
	char ln[160];
	unsigned nl = 0;

	if (!port_ok(port, "DXHCI"))
		return;
	reset_run();
	set_step("dxhci");
	if (!xh || !c->data || !(c->sids & 2u)) {
		tfinal("TBV DXHCI FAIL stage=state xh=0x%lx dma=%d sid1=%u (run tb pcidev %u with its DART first)", (unsigned long)xh, c->data != NULL, (c->sids >> 1) & 1u, port);
		return;
	}
	m = c->data;
	b = c->iova;
	cap0 = t_read32(NULL, xh);
	hcs1 = t_read32(NULL, xh + 4);
	hcs2 = t_read32(NULL, xh + 8);
	hcc1 = t_read32(NULL, xh + 0x10);
	dboff = t_read32(NULL, xh + 0x14) & ~3u;
	rts = t_read32(NULL, xh + 0x18) & ~0x1fu;
	cl = cap0 & 0xffu;
	np = hcs1 >> 24;
	nsp = ((hcs2 >> 27) & 0x1fu) | ((hcs2 >> 21) & 0x1fu) << 5;
	op = xh + cl;
	ir = xh + rts + 0x20;
	db = xh + dboff;
	if (T.fault || cl < 0x20 || !np || np > 8 || !dboff || !rts) {
		tfinal("TBV DXHCI FAIL stage=caps cap0=%08x hcs1=%08x dboff=%x rtsoff=%x fault=0x%lx", (unsigned)cap0, (unsigned)hcs1, (unsigned)dboff, (unsigned)rts, (unsigned long)T.fault);
		return;
	}
	for (x = (hcc1 >> 16) << 2, k = 0; x && x < 0x8000 && k < 32 && !T.fault; k++) { /* extended capabilities: Legacy Support (1), Supported Protocol (2) */
		uint32_t d0 = t_read32(NULL, xh + x);

		if ((d0 & 0xffu) == 1)
			legsup = d0;
		else if ((d0 & 0xffu) == 2) {
			uint32_t d2 = t_read32(NULL, xh + x + 8);
			unsigned o = d2 & 0xffu, n = (d2 >> 8) & 0xffu, i;

			for (i = 0; i < n; i++)
				if (o + i >= 1 && o + i <= 8)
					*((d0 >> 24) == 2 ? &u2 : &u3) |= 1u << (o + i - 1);
		}
		if (!((d0 >> 8) & 0xffu))
			break;
		x += ((d0 >> 8) & 0xffu) << 2;
	}
	ps = t_read32(NULL, op + 8) & 0xffffu;
	pg = ps ? 4096u << __builtin_ctz(ps) : 0;
	tw("TBMON dxhci: pre usbcmd=%08x usbsts=%08x pagesize=%u scratch=%u legsup=%08x usb2=%x usb3=%x iova=0x%lx dart err=%08x", (unsigned)t_read32(NULL, op), (unsigned)t_read32(NULL, op + 4), pg,
	   nsp, (unsigned)legsup, (unsigned)u2, (unsigned)u3, (unsigned long)b, (unsigned)t_read32(NULL, c->dart + D_ERR));
	if (T.fault || !pg || DX_SPB + (uint64_t)nsp * pg > PD_DMA_SZ) {
		tfinal("TBV DXHCI FAIL stage=scratch pagesize=%u scratch=%u fault=0x%lx", pg, nsp, (unsigned long)T.fault);
		return;
	}
	set_step("dxhci-reset");
	c->xrun = 1; /* from here tb off halts and resets it */
	if (t_read32(NULL, op) & 1u) {
		w32(op, t_read32(NULL, op) & ~1u);
		if (pq_poll(op + 4, 1, 1, 20000, &v, NULL)) {
			tfinal("TBV DXHCI FAIL stage=halt usbsts=%08x fault=0x%lx", (unsigned)v, (unsigned long)T.fault);
			return;
		}
	}
	w32(op, 2u); /* HCRST */
	r = pq_poll(op, 2u, 0, 1000000, &v, &t_rst);
	if (!r)
		r = pq_poll(op + 4, 0x800u, 0, 1000000, &sts, &t_cnr);
	if (r || T.fault) {
		tfinal("TBV DXHCI FAIL stage=reset usbcmd=%08x usbsts=%08x %luus fault=0x%lx", (unsigned)v, (unsigned)sts, t_rst + t_cnr, (unsigned long)T.fault);
		return;
	}
	memset(m, 0, PD_DMA_SZ);
	((uint64_t *)(m + DX_DCBAA))[0] = nsp ? b + DX_SPA : 0;
	for (k = 0; k < nsp; k++)
		((uint64_t *)(m + DX_SPA))[k] = b + DX_SPB + (uint64_t)k * pg;
	((uint64_t *)(m + DX_ERST))[0] = b + DX_EVT;
	((uint32_t *)(m + DX_ERST))[2] = DX_NEVT;
	((uint32_t *)(m + DX_CMD))[3] = 23u << 10 | 1u; /* No-Op Command TRB, cycle 1 */
	dc_civac_range(m, PD_DMA_SZ);
	sysop("dsb sy");
	w32(op + 0x38, DX_SLOTS);
	w64(op + 0x30, b + DX_DCBAA);
	w64(op + 0x18, (b + DX_CMD) | 1u);
	w32(ir, 1u); /* IMAN: IP cleared, IE 0 */
	w32(ir + 8, 1u);
	w64(ir + 0x18, b + DX_EVT);
	w64(ir + 0x10, b + DX_ERST);
	set_step("dxhci-run");
	w32(op, 1u); /* RS; INTE 0 */
	r = pq_poll(op + 4, 1u, 0, 100000, &sts, &t_run);
	tw("TBMON dxhci: reset %luus cnr %luus | dcbaap=%08x crcr=%08x erstba=%08x erdp=%08x config=%08x | run r=%d usbsts=%08x %luus", t_rst, t_cnr, (unsigned)t_read32(NULL, op + 0x30),
	   (unsigned)t_read32(NULL, op + 0x18), (unsigned)t_read32(NULL, ir + 0x10), (unsigned)t_read32(NULL, ir + 0x18), (unsigned)t_read32(NULL, op + 0x38), r, (unsigned)sts, t_run);
	if (r || T.fault || (sts & 0x1004u)) {
		tfinal("TBV DXHCI FAIL stage=run usbsts=%08x dart err=%08x fault=0x%lx", (unsigned)sts, (unsigned)t_read32(NULL, c->dart + D_ERR), (unsigned long)T.fault);
		return;
	}
	set_step("dxhci-noop");
	memset(&e, 0, sizeof e);
	e.ring = (uint32_t *)(m + DX_EVT);
	e.iova = b + DX_EVT;
	e.ccs = 1;
	t0 = get_ticks();
	w32(db, 0); /* host controller doorbell, target 0 = command ring */
	for (;;) {
		cc = dx_drain(&e, ir, b + DX_CMD);
		if (cc >= 0 || T.fault || us_since(t0) > 100000)
			break;
	}
	t_noop = us_since(t0);
	sts = t_read32(NULL, op + 4);
	tw("TBMON dxhci: noop cc=%d %luus events=%u:%s usbsts=%08x crcr=%08x dart err=%08x", cc, t_noop, e.n, e.log, (unsigned)sts, (unsigned)t_read32(NULL, op + 0x18),
	   (unsigned)t_read32(NULL, c->dart + D_ERR));
	set_step("dxhci-ports");
	t0 = get_ticks();
	for (;;) {
		enabled = 0;
		for (k = 0; k < np; k++) {
			psc[k] = t_read32(NULL, op + 0x400 + 0x10 * k);
			if (psc[k] & 2u)
				enabled |= 1u << k;
			else if ((psc[k] & 1u) && (u2 & (1u << k)) && !(rst & (1u << k)) && !(arg_mask & 1u)) {
				unsigned long tp = 0;

				rst |= 1u << k;
				w32(op + 0x400 + 0x10 * k, (psc[k] & DX_NEUTRAL) | 0x10u); /* PR */
				r = pq_poll(op + 0x400 + 0x10 * k, 1u << 21, 1u << 21, 300000, &v, &tp);
				w32(op + 0x400 + 0x10 * k, (v & DX_NEUTRAL) | 0x00fe0000u); /* change bits cleared */
				if (nl + 40 < sizeof ln)
					nl += (unsigned)snprintf(ln + nl, sizeof ln - nl, " p%u r=%d %08x %luus", k + 1, r, (unsigned)v, tp);
				psc[k] = t_read32(NULL, op + 0x400 + 0x10 * k);
				if (psc[k] & 2u)
					enabled |= 1u << k;
			}
		}
		dx_drain(&e, ir, 0);
		if (T.fault || enabled == (1u << np) - 1 || us_since(t0) > 1000000)
			break;
	}
	t_ports = us_since(t0);
	tw("TBMON dxhci: ports %luus portsc %08x %08x %08x %08x events=%u:%s", t_ports, (unsigned)psc[0], (unsigned)psc[1], (unsigned)psc[2], (unsigned)psc[3], e.n, e.log);
	tw("TBMON dxhci: port resets:%s", nl ? ln : " none");
	for (nl = 0, k = 0; k < np && k < 8; k++)
		nl += (unsigned)snprintf(ln + nl, sizeof ln - nl, " %u:%s%s/pls%u%s", k + 1, (u2 & (1u << k)) ? "u2-" : "u3-", dx_speed(psc[k]), (unsigned)((psc[k] >> 5) & 0xfu),
					 (psc[k] & 2u) ? "/en" : "");
	tfinal("TBV DXHCI %s noop_cc=%d noop_us=%lu ev=%u ports%s usbsts=%08x dart_err=%08x fault=0x%lx", cc == 1 && !T.fault ? "PASS" : "FAIL", cc, t_noop, e.n, ln,
	       (unsigned)t_read32(NULL, op + 4), (unsigned)t_read32(NULL, c->dart + D_ERR), (unsigned long)T.fault);
}

/* the firmware-out words [off, off + 4n) read between two equal transaction counters (a == b), as hw_atl2_shared_buffer_read_block */
static int dn_read(uint64_t nh, unsigned off, uint32_t *w, unsigned n)
{
	u64 t0 = get_ticks();
	unsigned i;

	while (!T.fault && us_since(t0) < 200000) {
		uint32_t t1 = t_read32(NULL, nh + 0x13000), t2;

		if ((t1 & 0xffffu) != (t1 >> 16))
			continue;
		for (i = 0; i < n; i++)
			w[i] = t_read32(NULL, nh + 0x13000 + off + 4 * i);
		t2 = t_read32(NULL, nh + 0x13000);
		if (t1 == t2)
			return 0;
	}
	return -1;
}

static void cmd_dnic(unsigned port)
{
	static const char *const rn[] = {"none", "10M", "100M", "1G", "2.5G", "5G", "10G"};
	struct pdctx *c = &PD[port - 2];
	uint64_t nh = c->nh;
	uint32_t ver[4] = {0}, lst = 0, mh = 0, ph = 0, dcap = 0, lkp = 0, ctl, opt, boot, v = 0;
	unsigned long t_fin = 0, t_phy = 0, t_link = 0;
	unsigned rate;
	int rv, rfin = 0;
	u64 t0;

	if (!port_ok(port, "DNIC"))
		return;
	reset_run();
	set_step("dnic");
	if (!nh) {
		tfinal("TBV DNIC FAIL stage=state (run tb pcidev %u first)", port);
		return;
	}
	boot = t_read32(NULL, nh + 0x3040);
	rv = dn_read(nh, 4, ver, 4);
	dn_read(nh, 0x14, &lst, 1);
	dn_read(nh, 0x610, &mh, 1);
	dn_read(nh, 0x620, &ph, 1);
	dn_read(nh, 0x648, &dcap, 1);
	dn_read(nh, 0x660, &lkp, 1);
	ctl = t_read32(NULL, nh + 0x12010);
	opt = t_read32(NULL, nh + 0x12018);
	tw("TBMON dnic: pre boot=%08x hfin=%08x mcpfin=%08x ver r=%d %08x %08x %08x %08x link=%08x", (unsigned)boot, (unsigned)t_read32(NULL, nh + 0xe00), (unsigned)t_read32(NULL, nh + 0xe04), rv,
	   (unsigned)ver[0], (unsigned)ver[1], (unsigned)ver[2], (unsigned)ver[3], (unsigned)lst);
	tw("TBMON dnic: pre mach=%08x phyh=%08x dcap=%08x lkp=%08x in ctl=%08x opt=%08x", (unsigned)mh, (unsigned)ph, (unsigned)dcap, (unsigned)lkp, (unsigned)ctl, (unsigned)opt);
	if (T.fault || ver[0] == 0xffffffffu) {
		tfinal("TBV DNIC FAIL stage=read fault=0x%lx", (unsigned long)T.fault);
		return;
	}
	if (!(arg_mask & 1u)) {
		set_step("dnic-up");
		if (arg_mask & 2u)
			goto wait;
		if (!c->nsaved) {
			c->nctl = ctl;
			c->nopt = opt;
			c->nsaved = 1;
		}
		w32(nh + 0x12010, (ctl & ~0xfu) | 1u);        /* link_control.mode = AQ_HOST_MODE_ACTIVE */
		w32(nh + 0x12018, (opt & ~0xff00u) | 0xff01u); /* link_options: link_up, rate_10M .. rate_10G */
		w32(nh + 0xe00, 1u);                           /* host_finished */
		rfin = pq_poll(nh + 0xe04, 1u, 0, 500000, &v, &t_fin);
wait:
		t0 = get_ticks();
		while (!T.fault && us_since(t0) < 3500000 && !(t_phy && t_link)) {
			if (!dn_read(nh, 0xc, &ver[2], 1) && ver[2] && !t_phy)
				t_phy = us_since(t0);
			if (!dn_read(nh, 0x14, &lst, 1) && ((lst >> 4) & 0xfu) && !t_link)
				t_link = us_since(t0);
		}
		dn_read(nh, 4, ver, 4);
		dn_read(nh, 0x14, &lst, 1);
		dn_read(nh, 0x610, &mh, 1);
		dn_read(nh, 0x620, &ph, 1);
		dn_read(nh, 0x660, &lkp, 1);
		tw("TBMON dnic: up fin r=%d %08x %luus wait %luus ver %08x %08x %08x %08x link=%08x", rfin, (unsigned)v, t_fin, us_since(t0), (unsigned)ver[0], (unsigned)ver[1], (unsigned)ver[2],
		   (unsigned)ver[3], (unsigned)lst);
		tw("TBMON dnic: up mach=%08x phyh=%08x lkp=%08x in ctl=%08x opt=%08x boot=%08x", (unsigned)mh, (unsigned)ph, (unsigned)lkp, (unsigned)t_read32(NULL, nh + 0x12010),
		   (unsigned)t_read32(NULL, nh + 0x12018), (unsigned)t_read32(NULL, nh + 0x3040));
	}
	rate = (lst >> 4) & 0xfu;
	tfinal("TBV DNIC %s phy=%u.%u.%u fw=%u.%u.%u link_state=%u rate=%s duplex=%u phy_ready=%u phy_temp=%d mac_ready=%u t_phy=%lu t_link=%lu boot=%08x fault=0x%lx",
	       ver[2] && ver[2] != 0xffffffffu && !T.fault ? "PASS" : "FAIL", (unsigned)(ver[2] & 0xffu), (unsigned)((ver[2] >> 8) & 0xffu), (unsigned)(ver[2] >> 16),
	       (unsigned)(ver[0] & 0xffu), (unsigned)((ver[0] >> 8) & 0xffu), (unsigned)(ver[0] >> 16), (unsigned)(lst & 0xfu), rate < 7 ? rn[rate] : "?", (unsigned)((lst >> 11) & 1u),
	       (unsigned)(ph & 1u), (int)(int8_t)((ph >> 8) & 0xffu), (unsigned)(mh & 1u), t_phy, t_link, (unsigned)boot, (unsigned long)T.fault);
}

/* tb off: the dock controller halted and reset, the NIC request words back, before the DART streams go */
static void pd_dev_down(struct pdctx *c)
{
	uint32_t v = 0, s = 0;
	int r1 = 0, r2 = 0;

	if (c->xrun && c->xh) {
		uint64_t op = c->xh + (t_read32(NULL, c->xh) & 0xffu);

		w32(op, t_read32(NULL, op) & ~1u);
		r1 = pq_poll(op + 4, 1u, 1u, 20000, &s, NULL);
		w32(op, 2u);
		r2 = pq_poll(op, 2u, 0, 1000000, &v, NULL);
		tw("TBMON off: dock xhci halt r=%d usbsts=%08x reset r=%d fault=0x%lx", r1, (unsigned)s, r2, (unsigned long)T.fault);
	}
	if (c->nsaved && c->nh) {
		w32(c->nh + 0x12010, c->nctl);
		w32(c->nh + 0x12018, c->nopt);
		w32(c->nh + 0xe00, 1u);
		tw("TBMON off: dock nic requests back ctl=%08x opt=%08x fault=0x%lx", (unsigned)c->nctl, (unsigned)c->nopt, (unsigned long)T.fault);
	}
	c->xrun = 0;
	c->nsaved = 0;
}

/* ---- tb u3mux <port> [arg]: the host side of the USB3 tunnel: usb-drd<port-1> pipehandler from dummy to the USB4 tunnel PIPE, the
 * macOS 27.3 AppleT8142USBXHCI::setUSB3Mode target 3 (tunnel) branch from mode 0 (private RE tb5-wave7/E-usb3.md): RXDETECT override
 * values 0 (+0x04 &= ~0xe), RXVALID override on (+0x00 |= 1), lock request + ack (only with AON bit 0), mux +0x0c: clock field off, 5 us,
 * PIPE_MODE 1, PIPE_CLK 2 (= 0x21), RXVALID / RXDETECT overrides off, lock release, then cfg+0x28 bit 30 (PIPE_PHY_READY). The tunnel
 * branch does NOT write NON_SELECTED_OVERRIDE (+0x20): it stays at the dummy value (0x...1002 = native PHY NPD 2 + native reset; usb.c
 * 0x9332 has those bits). macOS calls startUsingTunnel (a TB-stack message, no register) and only then opens the tunnel paths and the
 * adapter enables, so the order is tb u3mux, then tb tun <port> 2. Then PORTSC of the SS root port (ceiling 0.5 s for CCS).
 * arg: bits 7:0 mux (0 = 0x21); 0x100 also write NON_SELECTED NPD 3 (the direct-USB3 step, the wave 6 behaviour); 0x200 clear GUSB3PIPECTL
 * SUSPHY (bit 17) first; 0x400 no warm reset; 0x800 the xHCI tunables only (u3_tunables); 0x4000 SS root port power (PORTSC PP) off
 * before the mux and on after PIPE ready; 0x8000 power off and on only, the mux untouched; 0x10000 LTSSM trace (read only, u3_lt: 600 ms
 * of GDBGLTSSM / PORTSC2 changes with the tunnel's path counters, register dumps before and after; replaces the 0x2000 timeline);
 * 0x20000 the same register dump of the other TB port's drd at the end (read only); 0x40000 before the mux, copy the six DWC3 words the
 * boot init's reset hook writes during the xHCI reset (GCTL, GUSB2PHYCFG, GUSB3PIPECTL, CIO +0xcd38..+0xcd40) from the other TB port's
 * drd (u3_copyfix).
 * Volatile; the usb driver sets its dummy value again on its next bring-up. ---- */
static int u3_regs(unsigned port, u64 *xh, u64 *cfgb, u64 *ph)
{
	char path[24];
	int pathv[8];

	snprintf(path, sizeof path, "/arm-io/usb-drd%u", port - 1);
	return adt_path_offset_trace(adt, path, pathv) < 0 || adt_get_reg(adt, pathv, "reg", 0, xh, NULL) || adt_get_reg(adt, pathv, "reg", 1, cfgb, NULL) ||
	       adt_get_reg(adt, pathv, "reg", 3, ph, NULL);
}

/* PORTSC of the SS root port (port 2) until CCS, ceiling us; returns the last value */
static uint32_t u3_portsc_wait(u64 xh, unsigned long us, unsigned *ccs)
{
	u64 op = xh + (t_read32(NULL, xh) & 0xff), end = get_ticks() + (u64)us * mrs(CNTFRQ_EL0) / 1000000u;
	uint32_t ps2;

	*ccs = 0;
	do {
		ps2 = t_read32(NULL, op + 0x410);
		if (ps2 & 1u) {
			*ccs = 1;
			break;
		}
		udelay(1000); /* poll interval of a bounded wait (ceiling `end`) */
	} while (get_ticks() < end && !T.fault);
	return ps2;
}

/* tb u3mux <port> 0x800 [| 0x1000]: the usb-drd<port-1> xHCI tunables against the ADT, the macOS 27.3 AppleT8142USBXHCI::applyAllTunables
 * list (property, reg index, base offset; private RE tb5-wave7/E-usb3.md). ADT entry: 3 words (bits 23:0 offset, bits 31:24 width 0x20 =
 * 32 bit; mask; value), applied as (x & ~mask) | value. 0x800 reads and prints the entries that differ; with 0x1000 it also writes them.
 * Volatile registers only. */
static const struct {
	const char *name;
	uint8_t idx;
	uint16_t base;
} u3_tun[] = {
	{"tunable_BULK_FABRIC_DEFAULT", 6, 0},       {"tunable_PIPE_HANDLER_DEFAULT", 3, 0},      {"tunable_PIPE_HANDLER_HOST", 3, 0},
	{"tunable_PWR_CTRL_DEFAULT", 5, 0},          {"tunable_DRD_USB31_GBL_DEFAULT", 0, 0xc100}, {"tunable_DRD_USB31_GBL_HOST", 0, 0xc100},
	{"tunable_DRD_CIO_REGS_DEFAULT", 0, 0xcd20}, {"tunable_DRD_USB31_DBG_DEFAULT", 0, 0xd800}, {"tunable_DRD_USB31_CFG_HOST", 1, 0},
	{"tunable_LINK_REGS_DEFAULT", 7, 0},         {"tunable_AUSBC_DEBUG_DEFAULT", 8, 0},
};

static void u3_tunables(unsigned port, int apply)
{
	char path[24], sum[160];
	int pathv[8], off;
	unsigned i, k, n = 0, nd = 0, nw = 0, np = 0;
	size_t sl = 0;

	snprintf(path, sizeof path, "/arm-io/usb-drd%u", port - 1);
	if ((off = adt_path_offset_trace(adt, path, pathv)) < 0) {
		tfinal("TBV U3TUN FAIL stage=adt");
		return;
	}
	sum[0] = 0;
	for (i = 0; i < sizeof u3_tun / sizeof u3_tun[0]; i++) {
		u32 len = 0;
		const uint32_t *e = adt_getprop(adt, off, u3_tun[i].name, &len);
		u64 base = 0;
		char ln[200];
		size_t ll = 0;
		unsigned d = 0;

		if (!e || len < 12 || len % 12 || adt_get_reg(adt, pathv, "reg", u3_tun[i].idx, &base, NULL))
			continue;
		np++;
		ln[0] = 0;
		for (k = 0; k < len / 12; k++, e += 3) {
			u64 a = base + u3_tun[i].base + (e[0] & 0xffffffu);
			uint32_t cur, tgt;

			n++;
			if ((e[0] >> 24) != 0x20)
				continue;
			cur = t_read32(NULL, a);
			tgt = (cur & ~e[1]) | (e[2] & e[1]);
			if (cur == tgt)
				continue;
			d++;
			if (ll < sizeof ln - 40)
				ll += (size_t)snprintf(ln + ll, sizeof ln - ll, " %x:%08x>%08x", (unsigned)(u3_tun[i].base + (e[0] & 0xffffffu)), (unsigned)cur, (unsigned)tgt);
			if (apply) {
				w32(a, tgt);
				nw++;
			}
		}
		if (d) {
			nd += d;
			tw("TBMON u3tun: %s idx%u d=%u%s", u3_tun[i].name + 8, u3_tun[i].idx, d, ln);
			if (sl < sizeof sum - 24)
				sl += (size_t)snprintf(sum + sl, sizeof sum - sl, " %.10s=%u", u3_tun[i].name + 8, d);
		}
	}
	tfinal("TBV U3TUN %s props=%u entries=%u differ=%u written=%u%s fault=0x%lx", T.fault ? "FAIL" : "PASS", np, n, nd, nw, sum, (unsigned long)T.fault);
}

/* ---- tb dpaux <port> [flags]: DPCD / EDID of the sink behind the DP tunnel, read with the AP-side AUX engine dptx0-aux.
 * macOS 27.3 does exactly this on the dock (h0 log-dcp 86162-86630): while the pipe allocation of atc1-dpin1 was deferred, the AUX-only
 * UFP 5 ("dispext5", dptx0-aux) was connected to the dpin, AppleAUXDPTX::connectTo set its selects, the dpxbar got mux_select=9, the
 * dpin was made active and IODPDevice(dptx0-aux-core) read the sink's DPCD (sink count 1) within 7 ms. Run after `tb tun <port> 4`
 * (DP path + HPD at the host DP IN adapter 5 = dpin0). Steps, each one printed:
 *  R  dpin0 (atc<port-1>-dpin0 reg[0]) 0x00..0x10 read: HPD status b2 = level; 0x0c b0 DPTX_INACTIVE; 0x10 b0 its ack.
 *  P  PMGR GLOBAL_AUX_HPD_0 (dptx0-aux clock-gates / power-gates) on: AppleDPTX enableDeviceClock. Off under OpenBoot (HWQ-I-5: 0x244).
 *  C  dptx0-aux core (reg[0] of dptx0-aux, same PA as DP_TX_WRAP) words read.
 *  I  core init in AppleDPTXController::handlePowerOn order (27.0.1 KB decompiles): 0x18 |= 1, initRegisters (0x18 |= 0x61,
 *     0x1c |= 0x87, 0x2c 0x44 0x608 0x60c = 0, 0x6c4 = 0x1a5e, 0x1c[5:4] = 1), 0x18 &= ~1, initInterrupts (ack 0x3cc, 0x3e0 0x3e8 0x3ec
 *     0x3f8 = 0, 0x3c[10:8] = 1, 0x44 |= 0x800), initAux(false) (0x3dc = 3, 0x1c |= 4, 0x788 = 0x80, 0x390[2:0] = 0, 0x390[21:8] =
 *     0xc80, 0x390[4:3] = 3 (macOS: 3 unless vt+0x948 == 1; the reset value read 3, tb5-w8j-1; flag 0x20 writes 0), 0x1c &= ~4, 0x7a4 = aux_ch_ctl_2 = 0 (no ADT property), 0x7a0 = 0). initHPD is skipped.
 *  W  DP_TX_WRAP (AppleAUXDPTX::connectTo): 0x04[2:0] = 0 (HPD select: the dpin DFP has supportsHPD), 0x00[5:0] = AUX select
 *     getAuxSelValue = 3 * atc + dfp port (dpin0 = port 1) = 4 on atc1.
 *  X  atc<port-1>-dpxbar connect for DFP port 1 (dp_seq tb_dpxbar_connect fields): MUX0 0x44 [15:12] and [3:0] = 9 (UFP 5: 5 + 4).
 *  A  dpin0 0x08 |= 3 (incrementTunnelUse), 0x0c b0 = 0, wait 0x10 b0 == 0 (ceiling 1 s, macOS makeDPINAdapterPortActive).
 *  D  native AUX read (cmd 0x90) of DPCD 0x00000..0x0000f: 0x794..0x7a4 header, 0x790 = 0x200, 0x3dc = 3, 0x3f8 |= 3, 0x7a4 |= 1,
 *     then DP_INT_STA 0x3dc b0|b1 (ceiling 50 ms; macOS sleeps on the IRQ with 5 s), retried on status 2 / DEFER; AUX_CH_STA 0x780[3:0] (0 = done), AUX_RX_COMM
 *     0x78c[1:0] (0 ACK), count 0x790[8:0], bytes from 0xc00 + 4 i.
 *  E  only after an ACKed DPCD read: I2C-over-AUX at 0x50: write MOT (0x40) of offset 0, read MOT (0x50) of 16 bytes, stop (0x10,
 *     address only); EDID header 00 ff ff ff ff ff ff 00.
 * flags: 1 = steps R P C only (no core / wrap / dpxbar / dpin write), 2 = skip X, 4 = skip W, 8 = skip I, 0x10 = exchange the DP
 * capabilities first (DP IN CS_5 = DP OUT CS_4 and the reverse, USB4 / Linux tb_dp_xchg_caps; macOS: not seen), 0x20 = 0x390[4:3] = 0,
 * 0x40 = force HPD in the core (0x608 |= 0x30), 0x80 = 0x390[2:0] = 3 (the reset value) instead of 0, 0x100 = release the dpxbar resets of
 * UFP 5 (0x04 / 0x1c bit 10) and DFP 1 (0x34 bit 0); controls: 0x200 = AUX select of dpin1 (no tunnel there), 0x400 = dpin left inactive.
 * 0x800 = go on to the EDID step after a failed DPCD read. 0x1000 = after a good EDID block-0 header, read the WHOLE EDID (base + the
 * extension blocks of byte 126, at most 7; edid_read.h plans it): 16-byte I2C-over-AUX reads at 0x50, offset byte written before each read,
 * E-DDC segment pointer (I2C 0x30, one byte = block / 2) written before each read of a block >= 2; per block `TBV DPAUX EDIDFULL blk=N sum=ok|bad`
 * and 4 `TBV DPAUX EDID blk=N off=XX <32 bytes hex>` lines, then `TBV DPAUX EDIDFULL <port> blocks=N ok=<0|1> err=<step>`; no retry beyond
 * dpa_xfer's own bound. Whether the sink answers segment 0x30 over the tunnel is not known. With 0x10 the AUX waits (ceiling 2 s) for HPD at the DP IN to come back after the remote-cap writes. The AUX registers match the Analogix
 * DP layout (Linux drivers/gpu/drm/bridge/analogix/analogix_dp_reg.h: 0x390 AUX_HW_RETRY_CTL [4:3] retry interval 600..1800 us,
 * [2:0] retry count; 0x780 AUX_CH_STA status 0 OK, 1 NACK, 2 TIMEOUT, 3 UNKNOWN, 4 MUCH_DEFER, 5 TX_SHORT, 6 RX_SHORT, 8 I2C_NACK).
 * Volatile MMIO / config-space writes only; tb off makes the dpin inactive again and drops the gate. */
static struct dpa {
	uint64_t dpin, core, xbar;
	unsigned active;
} DPA[2];

static int dpa_pa(const char *path, uint64_t *pa)
{
	int tr[8];
	uint32_t len;

	if (adt_path_offset_trace(adt, path, tr) < 0)
		return -1;
	return adt_row(tr, 0, pa, &len);
}

static void dpa_rmw(uint64_t a, uint32_t clr, uint32_t set)
{
	w32(a, (t_read32(NULL, a) & ~clr) | set);
}

/* one AUX request; returns the AUX_CH_STA status nibble (0 = done), 0x10 = no completion bit within the ceiling, 0x20 = fault.
 * st: 0x3dc, 0x780, 0x78c, 0x790, 0x784 after the request. rd gets min(n, count) bytes. */
static unsigned dpa_xfer1(uint64_t c, unsigned cmd, uint32_t addr, unsigned n, const uint8_t *wr, uint8_t *rd, uint32_t st[5], unsigned *got)
{
	u64 end;
	uint32_t s = 0;
	unsigned i, cnt;

	*got = 0;
	w32(c + 0x790, 0x200u);
	for (i = 0; wr && i < n; i++)
		w32(c + 0xc00 + 4 * i, wr[i]);
	w32(c + 0x794, (n - 1) & 0xffu);
	w32(c + 0x798, addr & 0xffu);
	w32(c + 0x79c, (addr >> 8) & 0xffu);
	w32(c + 0x7a0, (cmd & 0xf0u) | ((addr >> 16) & 0xfu));
	dpa_rmw(c + 0x7a4, 2u, n ? 0u : 2u);
	w32(c + 0x3dc, 3u);
	dpa_rmw(c + 0x3f8, 0, 3u);
	dpa_rmw(c + 0x7a4, 0, 1u);
	end = get_ticks() + mrs(CNTFRQ_EL0) / 20; /* 50 ms ceiling of the wait for DP_INT_STA b0/b1 */
	do
		s = t_read32(NULL, c + 0x3dc);
	while (!(s & 3u) && !T.fault && get_ticks() < end);
	st[0] = s;
	st[1] = t_read32(NULL, c + 0x780);
	st[2] = t_read32(NULL, c + 0x78c);
	st[3] = t_read32(NULL, c + 0x790);
	st[4] = t_read32(NULL, c + 0x784);
	if (T.fault)
		return 0x20;
	if (!(s & 3u))
		return 0x10;
	w32(c + 0x3dc, s & 3u);
	cnt = st[3] & 0x1ffu;
	for (i = 0; rd && i < n && i < cnt; i++)
		rd[i] = (uint8_t)t_read32(NULL, c + 0xc00 + 4 * i);
	*got = i;
	return st[1] & 0xfu;
}

/* commitAuxTransactionWithRetries: AUX_CH_STA 2 (0xe00002ed in macOS) and a native DEFER (AUX_RX_COMM[1:0] = 2) are retried until a
 * deadline (status 3 too: ret - 0xe00002c0 = 10 is in its retry mask 0x200000000400); here 100 ms or 64 attempts (each attempt waits for the hardware reply timeout itself). dpa_tries: attempts of the last call. */
static unsigned dpa_tries;

static unsigned dpa_xfer(uint64_t c, unsigned cmd, uint32_t addr, unsigned n, const uint8_t *wr, uint8_t *rd, uint32_t st[5], unsigned *got)
{
	u64 end = get_ticks() + mrs(CNTFRQ_EL0) / 10;
	unsigned s;

	dpa_tries = 0;
	do {
		dpa_tries++;
		s = dpa_xfer1(c, cmd, addr, n, wr, rd, st, got);
		if (!(s == 2 || s == 3 || (s == 0 && (st[2] & 3u) == 2))) /* macOS retries 0xe00002ed (2) and 0xe00002ca (3, UNKNOWN) */
			break;
	} while (dpa_tries < 64 && get_ticks() < end);
	return s;
}

/* the whole EDID (flag 0x1000), requests planned by edid_read.h; every transfer goes through dpa_xfer. Returns blocks read; *ok = 1 when all
 * blocks were read with a good checksum; *err names the first failing step. */
static uint8_t dpa_edid_all[EDID_MAX_BLOCKS * EDID_BLOCK];

static unsigned dpa_edid_full(uint64_t c, int *ok, const char **err)
{
	uint32_t st[5], st2[5];
	struct edid_req r;
	unsigned b, i, k, nb = 1, got = 0, g2, s = 0, done = 0, bad = 0;
	uint8_t seg, off;

	*ok = 0;
	*err = "none";
	for (b = 0; b < nb; b++) {
		uint8_t *blk = dpa_edid_all + b * EDID_BLOCK;

		for (i = 0; i < edid_plan_block_count(b); i++) {
			const char *step;
			int fail;

			if (edid_plan_block(b, i, &r))
				break;
			seg = r.segment;
			off = r.offset;
			got = r.len;
			if (r.kind == EDID_REQ_SEG_WR) {
				step = "seg";
				s = dpa_xfer(c, 0x40, r.i2c, 1, &seg, NULL, st, &g2);
			} else {
				step = "off";
				s = dpa_xfer(c, 0x40, r.i2c, 1, &off, NULL, st, &g2);
				if (!s && !(st[2] & 0xfu)) {
					step = "rd";
					got = 0;
					s = dpa_xfer(c, 0x50, r.i2c, r.len, NULL, blk + (off & (EDID_BLOCK - 1u)), st, &got);
				}
			}
			fail = s || (st[2] & 0xfu) || got < r.len;
			if (fail)
				tw("TBV DPAUX EDIDFULL fail blk=%u req=%u step=%s i2c=%02x seg=%u off=%u sta=%x rx=%x got=%u tries=%u", b, i, step, r.i2c, r.segment, r.offset, s, (unsigned)(st[2] & 0xfu), got, dpa_tries);
			if (fail || r.kind == EDID_REQ_RD)
				(void)dpa_xfer(c, 0x10, EDID_I2C_DATA, 0, NULL, NULL, st2, &g2); /* stop; the failed step is not repeated */
			if (fail) {
				*err = step;
				return done;
			}
		}
		done = b + 1;
		if (!edid_block_sum_ok(blk))
			bad++;
		tw("TBV DPAUX EDIDFULL blk=%u sum=%s", b, edid_block_sum_ok(blk) ? "ok" : "bad");
		for (k = 0; k < 4; k++) {
			char hx[2 * 32 + 1];
			unsigned j;

			for (j = 0; j < 32; j++)
				snprintf(hx + 2 * j, 3, "%02x", blk[k * 32 + j]);
			tw("TBV DPAUX EDID blk=%u off=%02x %s", b, k * 32, hx);
		}
		if (b == 0) {
			if (blk[126] > EDID_MAX_EXT)
				tw("TBV DPAUX EDIDFULL byte126=%u capped to %u extension blocks", blk[126], EDID_MAX_EXT);
			nb = 1 + edid_ext_count(blk);
		}
	}
	if (bad)
		*err = "sum";
	else
		*ok = 1;
	return done;
}

static void dpa_down(unsigned port)
{
	struct dpa *d = &DPA[port - 2];

	if (!d->active || !d->dpin)
		return;
	set_step("dpaux-off");
	dpa_rmw(d->dpin + 0x0c, 0, 1u);
	(void)t_poll32(NULL, d->dpin + 0x10, 1u, 1u, 1000000u);
	dpa_rmw(d->dpin + 0x08, 3u, 0);
	tw("TBMON off: dpaux dpin inactive 0c=%08x 10=%08x fault=0x%lx", (unsigned)t_read32(NULL, d->dpin + 0x0c), (unsigned)t_read32(NULL, d->dpin + 0x10), (unsigned long)T.fault);
	d->active = 0;
}

/* path counters of the DP tunnel's AUX Tx (path 1) and AUX Rx (path 2) hops (counter space, 3 dwords at counter id * 3 of the in adapter):
 * before (snap = 0) and after (snap = 1) one AUX request; after, one line "router:adp/ctr dw0>dw0" per hop that has a counter */
static uint32_t dpa_ctr[2][2][OBCM_PATH_MAX_HOPS][3];

static void dpa_ctrs(int snap)
{
	struct obcm_tunnel *tn = NULL;
	char ln[300];
	size_t l = 0;
	unsigned id, p, k;

	for (id = 0; en_t && id < OBCM_TUN_MAX && !tn; id++) {
		struct obcm_tunnel *x = obcm_tun_get(en_t, id);

		if (x && x->used && x->kind == OBCM_TUN_DP)
			tn = x;
	}
	if (!tn)
		return;
	for (p = 1; p <= 2 && p < tn->npaths; p++)
		for (k = 0; k < tn->path[p].nhops; k++) {
			const struct obcm_hop *h = &tn->path[p].hop[k];
			uint32_t *v = dpa_ctr[snap][p - 1][k];

			v[0] = v[1] = v[2] = 0xffffffffu;
			if (h->counter == OBCM_NO_COUNTER)
				continue;
			(void)obcm_cfg_read(&en_cfg, en_e->rt[h->router].route, OBCM_SPACE_COUNTER, h->in_adp, (uint16_t)(h->counter * OBCM_COUNTER_DW), OBCM_COUNTER_DW, v);
			if (snap && l < sizeof ln - 60)
				l += (size_t)snprintf(ln + l, sizeof ln - l, " %s%lx:%u/%u %x>%x %x>%x %x>%x", p == 1 ? "tx" : "rx", (unsigned long)en_e->rt[h->router].route, h->in_adp, h->counter,
						      (unsigned)dpa_ctr[0][p - 1][k][0], (unsigned)v[0], (unsigned)dpa_ctr[0][p - 1][k][1], (unsigned)v[1], (unsigned)dpa_ctr[0][p - 1][k][2], (unsigned)v[2]);
		}
	en_drain();
	if (snap)
		tw("TBMON dpaux ctr:%s", l ? ln : " none");
}

#ifdef TB_DP_VIDEO
static uint8_t dpaux_ran[2];
#endif

static void cmd_dpaux(unsigned port)
{
	struct dpa *d = &DPA[port - 2];
	char path[32];
	uint32_t pin[5], cw[10], st[5], ps = 0, c2 = 0, gate_id = 0;
	const uint32_t *g;
	unsigned i, fl = arg_mask, atc = port - 1, sel = 3 * atc + 1, s, got = 0, n = 0;
	uint8_t dpcd[16], edid[16], off0 = 0;
	static const uint16_t creg[10] = {0x000, 0x004, 0x018, 0x01c, 0x390, 0x3c0, 0x3dc, 0x780, 0x78c, 0x7a4};
	int r;

	if (!port_ok(port, "DPAUX"))
		return;
#ifdef TB_DP_VIDEO
	dpaux_ran[port - 2] = 1; /* tb dpx link refuses this boot: dpaux leaves dpxbar 0x44 = mux 9 */
#endif
	reset_run();
	set_step("dpaux");
	if ((r = w_init())) {
		tfinal("TBV DPAUX FAIL stage=init r=%d %s", r, init_why(r));
		return;
	}
	snprintf(path, sizeof path, "/arm-io/atc%u-dpin0", atc);
	if (dpa_pa(path, &d->dpin) || dpa_pa("/arm-io/dptx0-aux", &d->core) || (snprintf(path, sizeof path, "/arm-io/atc%u-dpxbar", atc), dpa_pa(path, &d->xbar)) ||
	    node_gates("/arm-io/dptx0-aux", &g, &n, NULL) || !n) {
		tfinal("TBV DPAUX FAIL stage=adt dpin=0x%lx core=0x%lx xbar=0x%lx gates=%u", (unsigned long)d->dpin, (unsigned long)d->core, (unsigned long)d->xbar, n);
		return;
	}
	gate_id = g[0] & 0xffffu;
	if (en_e)
		(void)en_adp_rd(0, 5, 2, 1, &c2); /* host DP IN adapter 5: CS_2 bit 6 HPD (tb tun 4) */
	for (i = 0; i < 5; i++)
		pin[i] = t_read32(NULL, d->dpin + 4 * i);
	tw("TBMON dpaux R: dpin0 0x%lx 00-10=%08x %08x %08x %08x %08x hpd_lvl=%u | a5 cs2=%08x | core 0x%lx xbar 0x%lx gate %u", (unsigned long)d->dpin, (unsigned)pin[0], (unsigned)pin[1],
	   (unsigned)pin[2], (unsigned)pin[3], (unsigned)pin[4], (unsigned)((pin[0] >> 2) & 1), (unsigned)c2, (unsigned long)d->core, (unsigned long)d->xbar, (unsigned)gate_id);
	if (T.fault) {
		tfinal("TBV DPAUX FAIL stage=dpin-read fault=0x%lx", (unsigned long)T.fault);
		return;
	}
	if (dev_ix((uint16_t)gate_id) < 0 || power_gate(port, (uint16_t)gate_id, &ps)) {
		tfinal("TBV DPAUX FAIL stage=gate id=%u ix=%d ps=0x%08x fault=0x%lx", (unsigned)gate_id, dev_ix((uint16_t)gate_id), (unsigned)ps, (unsigned long)T.fault);
		return;
	}
	for (i = 0; i < 10; i++)
		cw[i] = t_read32(NULL, d->core + creg[i]);
	tw("TBMON dpaux C: 000=%08x 004=%08x 018=%08x 01c=%08x 390=%08x 3c0=%08x 3dc=%08x 780=%08x 78c=%08x 7a4=%08x fault=0x%lx", (unsigned)cw[0], (unsigned)cw[1], (unsigned)cw[2],
	   (unsigned)cw[3], (unsigned)cw[4], (unsigned)cw[5], (unsigned)cw[6], (unsigned)cw[7], (unsigned)cw[8], (unsigned)cw[9], (unsigned long)T.fault);
	if (T.fault || (fl & 1)) {
		tfinal("TBV DPAUX %s stage=reads gate=%u ps=0x%08x hpd_lvl=%u fault=0x%lx", T.fault ? "FAIL" : "PASS", (unsigned)gate_id, (unsigned)ps, (unsigned)((pin[0] >> 2) & 1),
		       (unsigned long)T.fault);
		return;
	}
	if ((fl & 0x10) && en_e) {
		uint32_t li = 0, lo = 0, rb1 = 0, rb2 = 0;
		struct obcm_router *xr = obcm_enum_find(en_e, 0x301);
		unsigned da = xr ? en_adp_of(xr, OBCM_ADP_DP_OUT) : 0;
		int r1 = en_adp_rd(0, 5, 4, 1, &li), r2 = da ? en_adp_rd(0x301, da, 4, 1, &lo) : -1, r3 = -1, r4 = -1;

		if (!r1 && !r2) {
			r3 = en_adp_rmw(0, 5, 5, 0xffffffffu, lo, &rb1);
			r4 = en_adp_rmw(0x301, da, 5, 0xffffffffu, li, &rb2);
		}
		en_drain();
		{ /* the remote-cap write drops HPD at the DP IN (tb5-w8j-2): wait for it to come back, ceiling 2 s */
			u64 end = get_ticks() + 2 * mrs(CNTFRQ_EL0);
			int rr;

			do {
				en_drain();
				rr = en_adp_rd(0, 5, 2, 1, &c2);
				if (!rr && (c2 & EN_DP_HPD))
					break;
				udelay(1000); /* poll interval of a bounded wait (ceiling `end`) */
			} while (get_ticks() < end && !T.fault);
		}
		tw("TBMON dpaux caps: in a5 local=%08x out 301:a%u local=%08x r=%d/%d/%d/%d in remote=%08x out remote=%08x a5 cs2=%08x t=%luus", (unsigned)li, da, (unsigned)lo, r1, r2, r3, r4,
		   (unsigned)rb1, (unsigned)rb2, (unsigned)c2, step_us());
	}
	set_step("dpaux-init");
	if (!(fl & 8)) {
		uint32_t v;

		dpa_rmw(d->core + 0x18, 0, 1u);
		dpa_rmw(d->core + 0x18, 0, 0x61u);
		dpa_rmw(d->core + 0x1c, 0, 0x87u);
		w32(d->core + 0x2c, 0);
		w32(d->core + 0x44, 0);
		w32(d->core + 0x608, 0);
		w32(d->core + 0x60c, 0);
		w32(d->core + 0x6c4, 0x1a5eu);
		dpa_rmw(d->core + 0x1c, 0x30u, 0x10u);
		dpa_rmw(d->core + 0x18, 1u, 0);
		v = t_read32(NULL, d->core + 0x3cc);
		w32(d->core + 0x3cc, v);
		w32(d->core + 0x3cc, 0);
		w32(d->core + 0x3e0, 0);
		w32(d->core + 0x3e8, 0);
		w32(d->core + 0x3ec, 0);
		w32(d->core + 0x3f8, 0);
		dpa_rmw(d->core + 0x3c, 0x700u, 0x100u);
		dpa_rmw(d->core + 0x44, 0, 0x800u);
		w32(d->core + 0x3dc, 3u);
		dpa_rmw(d->core + 0x1c, 0, 4u);
		w32(d->core + 0x788, 0x80u);
		dpa_rmw(d->core + 0x390, 7u, (fl & 0x80) ? 3u : 0);
		dpa_rmw(d->core + 0x390, 0x3fff00u, 0xc80u << 8);
		dpa_rmw(d->core + 0x390, 0x18u, (fl & 0x20) ? 0 : 0x18u);
		dpa_rmw(d->core + 0x1c, 4u, 0);
		w32(d->core + 0x7a4, 0);
		w32(d->core + 0x7a0, 0);
	}
	if (fl & 0x40) /* Analogix-family SYS_CTL_3 (Linux analogix_dp_reg.h 0x608): F_HPD | HPD_CTRL = force HPD in the core */
		dpa_rmw(d->core + 0x608, 0, 0x30u);
	if (!(fl & 4)) {
		dpa_rmw(d->core + 0x04, 7u, 0);
		dpa_rmw(d->core + 0x00, 0x3fu, (fl & 0x200) ? sel + 1 : sel); /* 0x200: control, the select of dpin1 (no tunnel there) */
	}
	{
		static const uint16_t xr[13] = {0x00, 0x04, 0x08, 0x1c, 0x20, 0x34, 0x38, 0x3c, 0x40, 0x44, 0x48, 0x4c, 0x800};
		uint32_t xv[13];

		for (i = 0; i < 13; i++)
			xv[i] = t_read32(NULL, d->xbar + xr[i]);
		tw("TBMON dpaux X0: xbar 00=%08x 04=%08x 08=%08x 1c=%08x 20=%08x 34=%08x 38=%08x 3c=%08x 40=%08x 44=%08x 48=%08x 4c=%08x 800=%08x", (unsigned)xv[0], (unsigned)xv[1], (unsigned)xv[2],
		   (unsigned)xv[3], (unsigned)xv[4], (unsigned)xv[5], (unsigned)xv[6], (unsigned)xv[7], (unsigned)xv[8], (unsigned)xv[9], (unsigned)xv[10], (unsigned)xv[11], (unsigned)xv[12]);
	}
	if (fl & 0x100) { /* dp_seq bring-up steps 2-3 for UFP 5 (bit 2 * 5 = 10) and DFP port 1 (dfpShift[1] = 0): resets released (macOS: not seen for UFP 5) */
		dpa_rmw(d->xbar + 0x04, 1u << 10, 0);
		dpa_rmw(d->xbar + 0x1c, 1u << 10, 0);
		dpa_rmw(d->xbar + 0x34, 1u, 0);
	}
	if (!(fl & 2)) {
		dpa_rmw(d->xbar + 0x44, 0xfu << 12, 9u << 12);
		dpa_rmw(d->xbar + 0x44, 0xfu, 9u);
	}
	set_step("dpaux-act");
	dpa_rmw(d->dpin + 0x08, 0, 3u);
	r = 0;
	if (!(fl & 0x400)) { /* 0x400: control, the dpin stays (or is made) inactive */
		dpa_rmw(d->dpin + 0x0c, 1u, 0);
		d->active = 1;
		r = t_poll32(NULL, d->dpin + 0x10, 1u, 0, 1000000u);
	} else if (d->active) {
		dpa_rmw(d->dpin + 0x0c, 0, 1u);
		r = t_poll32(NULL, d->dpin + 0x10, 1u, 1u, 1000000u);
	}
	tw("TBMON dpaux I/W/X/A: 000=%08x 004=%08x 608=%08x 01c=%08x 390=%08x xbar44=%08x dpin 00=%08x 08=%08x 0c=%08x 10=%08x ack r=%d t=%luus fault=0x%lx", (unsigned)t_read32(NULL, d->core),
	   (unsigned)t_read32(NULL, d->core + 4), (unsigned)t_read32(NULL, d->core + 0x608), (unsigned)t_read32(NULL, d->core + 0x1c), (unsigned)t_read32(NULL, d->core + 0x390),
	   (unsigned)t_read32(NULL, d->xbar + 0x44), (unsigned)t_read32(NULL, d->dpin), (unsigned)t_read32(NULL, d->dpin + 8), (unsigned)t_read32(NULL, d->dpin + 0xc),
	   (unsigned)t_read32(NULL, d->dpin + 0x10), r, step_us(), (unsigned long)T.fault);
	if (T.fault) {
		tfinal("TBV DPAUX FAIL stage=setup fault=0x%lx (tb off %u)", (unsigned long)T.fault, port);
		return;
	}
	set_step("dpaux-dpcd");
	memset(dpcd, 0, sizeof dpcd);
	dpa_ctrs(0);
	s = dpa_xfer(d->core, 0x90, 0, 16, NULL, dpcd, st, &got);
	dpa_ctrs(1);
	tw("TBMON dpaux D: sta=%x tries=%u 3dc=%08x 780=%08x 78c=%08x 790=%08x 784=%08x 3c0=%08x 3cc=%08x 920=%08x got=%u t=%luus", s, dpa_tries, (unsigned)st[0], (unsigned)st[1],
	   (unsigned)st[2], (unsigned)st[3], (unsigned)st[4], (unsigned)t_read32(NULL, d->core + 0x3c0), (unsigned)t_read32(NULL, d->core + 0x3cc), (unsigned)t_read32(NULL, d->core + 0x920), got,
	   step_us());
	if (s && en_e) { /* the host DP IN adapter after the failed request */
		uint32_t cs[7] = {0};
		int rr = en_adp_rd(0, 5, 0, 7, cs);

		en_drain();
		tw("TBMON dpaux D: a5 r=%d cs0-6=%08x %08x %08x %08x %08x %08x %08x", rr, (unsigned)cs[0], (unsigned)cs[1], (unsigned)cs[2], (unsigned)cs[3], (unsigned)cs[4], (unsigned)cs[5],
		   (unsigned)cs[6]);
	}
	if ((s || (st[2] & 3u) || got < 16) && !(fl & 0x800)) {
		tfinal("TBV DPAUX FAIL stage=dpcd sta=%x tries=%u rx=%x got=%u 3dc=%08x 780=%08x 784=%08x hpd_lvl=%u ack=%d (tb off %u)", s, dpa_tries, (unsigned)(st[2] & 0xfu), got, (unsigned)st[0], (unsigned)st[1],
		       (unsigned)st[4], (unsigned)((t_read32(NULL, d->dpin) >> 2) & 1), r, port);
		return;
	}
	set_step("dpaux-edid");
	memset(edid, 0, sizeof edid);
	s = dpa_xfer(d->core, 0x40, 0x50, 1, &off0, NULL, st, &got);
	if (!s && !(st[2] & 0xfu))
		s = dpa_xfer(d->core, 0x50, 0x50, 16, NULL, edid, st, &got);
	{
		uint32_t st2[5];
		unsigned g2;

		(void)dpa_xfer(d->core, 0x10, 0x50, 0, NULL, NULL, st2, &g2);
	}
	tw("TBMON dpaux E: sta=%x tries=%u 780=%08x 78c=%08x 790=%08x got=%u", s, dpa_tries, (unsigned)st[1], (unsigned)st[2], (unsigned)st[3], got);
	i = edid[0] == 0 && edid[1] == 0xff && edid[2] == 0xff && edid[3] == 0xff && edid[4] == 0xff && edid[5] == 0xff && edid[6] == 0xff && edid[7] == 0;
	if ((fl & 0x1000) && i && !s && !(st[2] & 0xfu)) {
		int fok;
		const char *ferr;
		unsigned nbk;

		set_step("dpaux-edidfull");
		nbk = dpa_edid_full(d->core, &fok, &ferr);
		tfinal("TBV DPAUX EDIDFULL %u blocks=%u ok=%d err=%s", port, nbk, fok, ferr);
	}
	tfinal("TBV DPAUX %s dpcd=%02x%02x%02x%02x %02x%02x%02x%02x %02x%02x%02x%02x %02x%02x%02x%02x rev=%x.%x rate=0x%02x lanes=%u edid sta=%x rx=%x got=%u %02x%02x%02x%02x%02x%02x%02x%02x "
	       "mfg=%02x%02x prod=%02x%02x hdr=%s fault=0x%lx",
	       i ? "PASS" : "PARTIAL", dpcd[0], dpcd[1], dpcd[2], dpcd[3], dpcd[4], dpcd[5], dpcd[6], dpcd[7], dpcd[8], dpcd[9], dpcd[10], dpcd[11], dpcd[12], dpcd[13], dpcd[14], dpcd[15],
	       dpcd[0] >> 4, dpcd[0] & 0xf, dpcd[1], dpcd[2] & 0x1fu, s, (unsigned)(st[2] & 0xfu), got, edid[0], edid[1], edid[2], edid[3], edid[4], edid[5], edid[6], edid[7], edid[8], edid[9],
	       edid[10], edid[11], i ? "ok" : "bad", (unsigned long)T.fault);
}

/* PORTSC PP (bit 9) of the SS root port to `on`, the other RO/RWS bits written back unchanged and no RW1C bit; waits for the readback
 * (ceiling 20 ms). macOS keeps usb-drd1-port-ss powered off until the tunnel starts ("cableChangeOccurred: powering on" in the same ms
 * as IOTBTTunnelUSBClientInterface::startUsingTunnel, capture 2026-12-06); without HCCPARAMS1 PPC the bit is read-only and stays 1. */
static uint32_t u3_pp(u64 op, int on)
{
	uint32_t ps = t_read32(NULL, op + 0x410);
	u64 end = get_ticks() + mrs(CNTFRQ_EL0) / 50;

	w32(op + 0x410, (ps & DX_NEUTRAL & ~(1u << 9)) | (on ? 1u << 9 : 0));
	do {
		ps = t_read32(NULL, op + 0x410);
		if (!!(ps & (1u << 9)) == !!on)
			break;
		udelay(100); /* poll interval of a bounded wait (ceiling `end`) */
	} while (get_ticks() < end && !T.fault);
	return ps;
}

/* tb u3mux flag 0x10000, read only: n words from base in one line */
static void u3_words(const char *tag, const char *what, u64 base, unsigned n)
{
	char b[160];
	size_t l = 0;
	unsigned i;

	b[0] = 0;
	for (i = 0; i < n && l < sizeof b - 10; i++)
		l += (size_t)snprintf(b + l, sizeof b - l, " %08x", (unsigned)t_read32(NULL, base + 4u * i));
	tw("TBMON u3d %s %s:%s", tag, what, b);
}

/* flag 0x10000, read only: pipehandler +0x00..+0x3c, drd cfg +0x00..+0x3c, the DWC3 global words +0xc100..+0xc13c and +0xc600..+0xc63c,
 * the PHY config and port words, the CIO block +0xcd20..+0xcd5c and the link block +0xd000..+0xd07c (SS port 0) */
static void u3_dump(const char *tag, u64 xh, u64 op, u64 cfgb, u64 ph)
{
	u3_words(tag, "ph+00", ph, 16);
	u3_words(tag, "cfg+00", cfgb, 16);
	u3_words(tag, "gbl c100", xh + 0xc100, 16);
	u3_words(tag, "gbl c600", xh + 0xc600, 16);
	tw("TBMON u3d %s u2cfg=%08x pipectl=%08x c680=%08x c684=%08x portsc2=%08x pmsc=%08x li=%08x", tag, (unsigned)t_read32(NULL, xh + 0xc200), (unsigned)t_read32(NULL, xh + 0xc2c0),
	   (unsigned)t_read32(NULL, xh + 0xc680), (unsigned)t_read32(NULL, xh + 0xc684), (unsigned)t_read32(NULL, op + 0x410), (unsigned)t_read32(NULL, op + 0x414),
	   (unsigned)t_read32(NULL, op + 0x418));
	u3_words(tag, "cio cd20", xh + 0xcd20, 16);
	u3_words(tag, "link d000", xh + 0xd000, 16);
	u3_words(tag, "link d040", xh + 0xd040, 16);
}

/* flag 0x10000: LTSSM trace, read only. The drd debug word GDBGLTSSM (+0xc164; DWC3 layout: link state bits 25:22, substate 21:18, the
 * low bits PIPE-side debug state; this decode is INFERRED, the raw OR / AND are printed) and PORTSC2, read back to back for `us`, and
 * every 4 ms dword 0 of the path counters of the USB3 tunnel hops (c0 = path 0 hop 0, c1 = path 0 hop 1, c2 = path 1 hop 0, c3 = path 1
 * hop 1; the summary names route:adapter/counter of each). One event per change of bits 25:18, of PLS / CCS or of a counter (the first
 * U3LT_EV, then the last U3LT_TAIL), and the time spent in each Polling substate. The lines are printed after the window. */
#define U3LT_EV 40u
#define U3LT_TAIL 8u
struct u3ev {
	uint32_t us;
	uint32_t v;    /* kind 0: link << 12 | substate << 8 | PLS << 1 | CCS; else counter dword 0 */
	uint8_t kind;  /* 0 LTSSM / PORTSC, 1..4 counter c0..c3 */
};
static struct u3ev u3ev_h[U3LT_EV], u3ev_t[U3LT_TAIL];

static void u3_ev(unsigned *nev, unsigned *ntail, uint32_t us, uint8_t kind, uint32_t v)
{
	struct u3ev e;

	e.us = us;
	e.v = v;
	e.kind = kind;
	if (*nev < U3LT_EV)
		u3ev_h[(*nev)++] = e;
	else
		u3ev_t[(*ntail)++ % U3LT_TAIL] = e;
}

static size_t u3_ev_fmt(char *b, size_t cap, size_t l, const struct u3ev *e)
{
	if (l >= cap)
		return l;
	if (!e->kind)
		return l + (size_t)snprintf(b + l, cap - l, " %u.%03u:L%x.%x/%x%s", (unsigned)(e->us / 1000u), (unsigned)(e->us % 1000u), (unsigned)((e->v >> 12) & 0xf),
					    (unsigned)((e->v >> 8) & 0xf), (unsigned)((e->v >> 1) & 0xf), (e->v & 1u) ? "c" : "");
	return l + (size_t)snprintf(b + l, cap - l, " %u.%03u:c%u=%x", (unsigned)(e->us / 1000u), (unsigned)(e->us % 1000u), (unsigned)(e->kind - 1u), (unsigned)e->v);
}

static uint32_t u3_ctr(const struct obcm_hop *h, uint64_t route)
{
	uint32_t x = 0;

	if (obcm_cfg_read(&en_cfg, route, OBCM_SPACE_COUNTER, h->in_adp, (uint16_t)(h->counter * OBCM_COUNTER_DW), 1, &x))
		return 0xeeeeeeeeu;
	return x;
}

static void u3_lt(unsigned port, u64 xh, u64 op, unsigned long us)
{
	const struct obcm_hop *ch[4] = {NULL, NULL, NULL, NULL};
	struct obcm_tunnel *tn = NULL;
	uint64_t cr[4] = {0, 0, 0, 0};
	uint32_t cv[4] = {0, 0, 0, 0}, c0[4] = {0, 0, 0, 0}, v = 0, p = 0, key, lkey = ~0u, vor = 0, vand = ~0u, last = 0, chg = 0, reads = 0;
	u64 f = mrs(CNTFRQ_EL0), t0, now, end, nextc, tp, sub_t[16];
	unsigned nev = 0, ntail = 0, i, k, lsub = 0xffu;
	char b[200];
	size_t l = 0;

	for (i = 0; i < 16; i++)
		sub_t[i] = 0;
	if (en_valid[port - 2] && EN.c == &H5[port - 2] && en_e && en_t)
		for (i = 0; i < OBCM_TUN_MAX && !tn; i++) {
			struct obcm_tunnel *x = obcm_tun_get(en_t, i);

			if (x && x->used && x->kind == OBCM_TUN_USB3)
				tn = x;
		}
	for (i = 0; tn && i < tn->npaths && i < 2; i++)
		for (k = 0; k < tn->path[i].nhops && k < 2; k++) {
			const struct obcm_hop *h = &tn->path[i].hop[k];

			if (h->counter == OBCM_NO_COUNTER)
				continue;
			ch[2 * i + k] = h;
			cr[2 * i + k] = en_e->rt[h->router].route;
		}
	for (k = 0; k < 4; k++)
		if (ch[k])
			c0[k] = cv[k] = u3_ctr(ch[k], cr[k]);
	t0 = tp = nextc = get_ticks();
	end = t0 + (u64)us * f / 1000000u;
	do {
		now = get_ticks();
		if (now >= nextc) { /* counter round, every 4 ms */
			en_drain();
			for (k = 0; k < 4; k++) {
				uint32_t x;

				if (!ch[k])
					continue;
				x = u3_ctr(ch[k], cr[k]);
				if (x != cv[k]) {
					u3_ev(&nev, &ntail, (uint32_t)ticks_to_usecs(get_ticks() - t0), (uint8_t)(k + 1), x);
					cv[k] = x;
				}
			}
			nextc = get_ticks() + f / 250u;
		}
		v = t_read32(NULL, xh + 0xc164);
		p = t_read32(NULL, op + 0x410);
		now = get_ticks();
		reads++;
		vor |= v;
		vand &= v;
		if (v != last)
			chg++;
		last = v;
		if (lsub != 0xffu)
			sub_t[lsub] += now - tp;
		tp = now;
		lsub = ((v >> 22) & 0xf) == 7 ? (v >> 18) & 0xf : 0xffu;
		key = (((v >> 22) & 0xf) << 12) | (((v >> 18) & 0xf) << 8) | (((p >> 5) & 0xf) << 1) | (p & 1u);
		if (key != lkey) {
			u3_ev(&nev, &ntail, (uint32_t)ticks_to_usecs(now - t0), 0, key);
			lkey = key;
		}
	} while (now < end && !T.fault);
	tw("TBMON u3lt: reads=%u chg=%u or=%08x and=%08x last=%08x portsc2=%08x events=%u+%u fault=0x%lx", (unsigned)reads, (unsigned)chg, (unsigned)vor, (unsigned)vand, (unsigned)v, (unsigned)p,
	   nev, ntail, (unsigned long)T.fault);
	b[0] = 0;
	for (k = 0; k < 4; k++)
		if (ch[k] && l < sizeof b - 50)
			l += (size_t)snprintf(b + l, sizeof b - l, " c%u=%lx:%u/%u %x>%x", k, (unsigned long)cr[k], ch[k]->in_adp, ch[k]->counter, (unsigned)c0[k], (unsigned)cv[k]);
	tw("TBMON u3lt ctr [ms.us:Llink.sub/pls, c=ccs]:%s", l ? b : " none");
	l = 0;
	b[0] = 0;
	for (i = 0; i < 16; i++)
		if (sub_t[i] && l < sizeof b - 20)
			l += (size_t)snprintf(b + l, sizeof b - l, " s%x=%luus", i, (unsigned long)ticks_to_usecs(sub_t[i]));
	tw("TBMON u3lt polling substate time:%s", l ? b : " none");
	for (i = 0; i < nev; i += 9) {
		l = 0;
		b[0] = 0;
		for (k = i; k < nev && k < i + 9; k++)
			l = u3_ev_fmt(b, sizeof b, l, &u3ev_h[k]);
		tw("TBMON u3lt ev:%s", b);
	}
	if (ntail) {
		l = 0;
		b[0] = 0;
		for (k = ntail > U3LT_TAIL ? ntail - U3LT_TAIL : 0; k < ntail; k++)
			l = u3_ev_fmt(b, sizeof b, l, &u3ev_t[k % U3LT_TAIL]);
		tw("TBMON u3lt tail (last %u of %u):%s", ntail > U3LT_TAIL ? U3LT_TAIL : ntail, ntail, b);
	}
}

/* flag 0x20000, read only: the same dump of the other TB port's drd (port 2 <-> 3; never port 1), for a field-by-field comparison with a
 * controller that went through a full power-up. The fault state of this command is kept aside meanwhile. */
static void u3_other(unsigned port)
{
	u64 xh = 0, cfgb = 0, ph = 0, op;
	uint64_t keep = T.fault;
	unsigned other = port == 2 ? 3 : 2;
	char tag[8];

	snprintf(tag, sizeof tag, "drd%u", other - 1);
	if (u3_regs(other, &xh, &cfgb, &ph)) {
		tw("TBMON u3d %s: no ADT reg", tag);
		return;
	}
	T.fault = 0;
	op = xh + (t_read32(NULL, xh) & 0xff);
	u3_dump(tag, xh, op, cfgb, ph);
	if (T.fault)
		tw("TBMON u3d %s: read fault addr=0x%lx", tag, (unsigned long)T.fault);
	T.fault = keep;
}

/* flag 0x40000, before the mux: the six DWC3 words the boot init's reset hook (openboot_usb_raw.c reset_dwc3) changes with
 * read-modify-writes issued right after the xHCI reset is started, copied from the other TB port's drd, whose paced bring-up issues the
 * same writes later (u3_dump: on drd1 GCTL 0x00001000, GUSB2PHYCFG 0x00000040, GUSB3PIPECTL 0x00020000, each only the bits of its last
 * write, against 0x00691006 / 0x02102540 / 0x01021102 on drd2): GCTL, GUSB2PHYCFG, GUSB3PIPECTL and CIO +0xcd38 / +0xcd3c / +0xcd40,
 * then +0xcd40 bits 23:16 = 0x1e (tunable_DRD_CIO_REGS_DEFAULT, applied after the reset as macOS does). Volatile. */
static void u3_copyfix(unsigned port, u64 xh)
{
	static const uint16_t off[6] = {0xc110, 0xc200, 0xc2c0, 0xcd38, 0xcd3c, 0xcd40};
	u64 oxh = 0, ocfg = 0, oph = 0;
	uint64_t keep = T.fault;
	uint32_t v[6], b[6], a[6];
	unsigned i, other = port == 2 ? 3 : 2;

	if (u3_regs(other, &oxh, &ocfg, &oph)) {
		tw("TBMON u3mux: copyfix: no ADT reg for port %u", other);
		return;
	}
	T.fault = 0;
	for (i = 0; i < 6; i++)
		v[i] = t_read32(NULL, oxh + off[i]);
	if (T.fault) {
		tw("TBMON u3mux: copyfix: read fault addr=0x%lx on port %u, nothing written", (unsigned long)T.fault, other);
		T.fault = keep;
		return;
	}
	T.fault = keep;
	v[5] = (v[5] & ~0x00ff0000u) | 0x001e0000u;
	for (i = 0; i < 6; i++) {
		b[i] = t_read32(NULL, xh + off[i]);
		w32(xh + off[i], v[i]);
		a[i] = t_read32(NULL, xh + off[i]);
	}
	tw("TBMON u3mux: copyfix from port %u: gctl %08x>%08x u2cfg %08x>%08x pipectl %08x>%08x cd38 %08x>%08x cd3c %08x>%08x cd40 %08x>%08x", other, (unsigned)b[0], (unsigned)a[0],
	   (unsigned)b[1], (unsigned)a[1], (unsigned)b[2], (unsigned)a[2], (unsigned)b[3], (unsigned)a[3], (unsigned)b[4], (unsigned)a[4], (unsigned)b[5], (unsigned)a[5]);
}

static void cmd_u3mux(unsigned port)
{
	u64 xh = 0, cfgb = 0, ph = 0, op, end;
	unsigned mux = (arg_mask & 0xff) ? (arg_mask & 0xff) : 0x21, fl = arg_mask & ~0xffu, ack = 0, ns, rdy = 0, ccs = 0;
	uint32_t b[8], v, ps2 = 0, a4 = 0, pc0, pc1;

	if (!port_ok(port, "U3MUX"))
		return;
	reset_run();
	set_step("u3mux");
	if (fl & 0x800) {
		u3_tunables(port, !!(fl & 0x1000));
		return;
	}
	if (u3_regs(port, &xh, &cfgb, &ph)) {
		tfinal("TBV U3MUX FAIL stage=adt");
		return;
	}
	op = xh + (t_read32(NULL, xh) & 0xff);
	b[0] = t_read32(NULL, ph + 0x00); b[1] = t_read32(NULL, ph + 0x04); b[2] = t_read32(NULL, ph + 0x0c); b[3] = t_read32(NULL, ph + 0x14);
	b[4] = t_read32(NULL, ph + 0x1c); b[5] = t_read32(NULL, ph + 0x20); b[6] = t_read32(NULL, cfgb + 0x28); b[7] = t_read32(NULL, op + 0x410);
	pc0 = t_read32(NULL, xh + 0xc2c0);
	tw("TBMON u3mux: xh=0x%lx cfg=0x%lx ph=0x%lx before ovr=%08x val=%08x mux=%08x ack=%08x aon=%08x ns=%08x cfg28=%08x portsc2=%08x pipectl=%08x usbsts=%08x fl=0x%x",
	   (unsigned long)xh, (unsigned long)cfgb, (unsigned long)ph, (unsigned)b[0], (unsigned)b[1], (unsigned)b[2], (unsigned)b[3], (unsigned)b[4], (unsigned)b[5], (unsigned)b[6], (unsigned)b[7],
	   (unsigned)pc0, (unsigned)t_read32(NULL, op + 4), fl);
	if (T.fault) {
		tfinal("TBV U3MUX FAIL stage=state fault=0x%lx", (unsigned long)T.fault);
		return;
	}
	if (fl & 0x10000)
		u3_dump("before", xh, op, cfgb, ph);
	if (fl & 0x40000)
		u3_copyfix(port, xh);
	if (fl & 0xc000) { /* SS root port power off first (macOS: the port is unpowered until the tunnel starts) */
		v = u3_pp(op, 0);
		tw("TBMON u3mux: pp off portsc2=%08x hcc1=%08x t=%luus", (unsigned)v, (unsigned)t_read32(NULL, xh + 0x10), step_us());
	}
	if (fl & 0x8000) { /* power cycle only, the PIPE mux untouched */
		v = u3_pp(op, 1);
		tw("TBMON u3mux: pp on portsc2=%08x t=%luus", (unsigned)v, step_us());
		goto link_wait;
	}
	if (fl & 0x200)
		w32(xh + 0xc2c0, pc0 & ~(1u << 17)); /* GUSB3PIPECTL SUSPHY off */
	pc1 = t_read32(NULL, xh + 0xc2c0);
	w32(ph + 0x04, t_read32(NULL, ph + 0x04) & 0xfffffff1u);
	w32(ph + 0x00, t_read32(NULL, ph + 0x00) | 1u);
	if (b[4] & 1u) { /* lock handshake only with the controller running (AON bit 0), as macOS */
		w32(ph + 0x10, t_read32(NULL, ph + 0x10) | 1u);
		end = get_ticks() + mrs(CNTFRQ_EL0) / 160; /* 6 ms */
		while (!((ack = t_read32(NULL, ph + 0x14)) & 1u) && get_ticks() < end && !T.fault)
			;
	}
	if (fl & 0x100) { /* direct-USB3 step S7 (not in the macOS tunnel branch) */
		w32(ph + 0x20, (t_read32(NULL, ph + 0x20) & 0xffffeff0u) | 3u);
		end = get_ticks() + mrs(CNTFRQ_EL0) / 1000;
		do
			ns = t_read32(NULL, ph + 0x20);
		while (!((ns & 0xf) == 3 && !(ns & 0x1000)) && get_ticks() < end && !T.fault);
	}
	ns = t_read32(NULL, ph + 0x20);
	w32(ph + 0x0c, t_read32(NULL, ph + 0x0c) & ~0x70u);
	udelay(5); /* macOS IODelay(5) between the clock and the mode field */
	w32(ph + 0x0c, (t_read32(NULL, ph + 0x0c) & ~3u) | (mux & 3u));
	w32(ph + 0x0c, (t_read32(NULL, ph + 0x0c) & ~0x70u) | (mux & 0x70u));
	w32(ph + 0x00, t_read32(NULL, ph + 0x00) & ~1u);
	w32(ph + 0x00, t_read32(NULL, ph + 0x00) & ~4u);
	if (b[4] & 1u) {
		w32(ph + 0x10, t_read32(NULL, ph + 0x10) & ~1u);
		end = get_ticks() + mrs(CNTFRQ_EL0) / 160;
		while ((t_read32(NULL, ph + 0x14) & 1u) && get_ticks() < end && !T.fault)
			;
	}
	end = get_ticks() + mrs(CNTFRQ_EL0) / 10;
	do {
		v = t_read32(NULL, cfgb + 0x28);
		if (v & (1u << 30)) {
			rdy = 1;
			break;
		}
		udelay(100); /* poll interval of a bounded wait (ceiling `end`) */
	} while (get_ticks() < end && !T.fault);
	tw("TBMON u3mux: lock ack=%08x ns=%08x mux=%08x cfg28=%08x ready=%u pipectl=%08x t=%luus", (unsigned)ack, (unsigned)ns, (unsigned)t_read32(NULL, ph + 0x0c), (unsigned)v, rdy, (unsigned)pc1,
	   step_us());
	if (fl & 0x4000) { /* power back on with the PIPE on the tunnel */
		v = u3_pp(op, 1);
		tw("TBMON u3mux: pp on portsc2=%08x t=%luus", (unsigned)v, step_us());
	}
link_wait:
	if (fl & 0x10000) { /* LTSSM trace (read only), 600 ms, then the state after it */
		u3_lt(port, xh, op, 600000);
		u3_dump("after", xh, op, cfgb, ph);
	} else if ((fl & 0x2000) && en_valid[port - 2] && EN.c == &H5[port - 2] && en_e) { /* timeline of both USB3 adapters and the SS port after the mux, 500 ms */
		struct obcm_router *dvr = obcm_enum_find(en_e, 0x1);
		unsigned ha = en_adp_of(&en_e->rt[0], OBCM_ADP_USB3_DOWN), da = dvr ? en_adp_of(dvr, OBCM_ADP_USB3_UP) : 0;

		if (ha && da)
			u3_watch("mux", 0x1, ha, da, xh, 500000);
	}
	ps2 = u3_portsc_wait(xh, 500000, &ccs);
	if (!ccs && !T.fault && !(fl & 0x400)) { /* SS.Inactive (PLS 6) or still RxDetect: one warm port reset (PORTSC WPR bit 31; PP, PIC and wake bits kept, no RW1C bit written) */
		tw("TBMON u3mux: portsc2=%08x after 0.5 s: warm reset t=%luus", (unsigned)ps2, step_us());
		w32(op + 0x410, (ps2 & 0x0e00c200u) | (1u << 31));
		end = get_ticks() + 2 * mrs(CNTFRQ_EL0);
		do {
			ps2 = t_read32(NULL, op + 0x410);
			if ((ps2 & 1u) && !(ps2 & (1u << 31))) {
				ccs = 1;
				break;
			}
			udelay(1000); /* poll interval of a bounded wait (ceiling `end`) */
		} while (get_ticks() < end && !T.fault);
	}
	if (en_valid[port - 2] && EN.c == &H5[port - 2] && en_e) {
		unsigned ha = en_adp_of(&en_e->rt[0], OBCM_ADP_USB3_DOWN);

		en_drain();
		if (ha)
			en_adp_rd(0, ha, 4, 1, &a4);
	}
	if (fl & 0x20000)
		u3_other(port);
	tfinal("TBV U3MUX %s mux=%08x ns=%08x ready=%u portsc2=%08x ccs=%u pls=%u speed=%u host_usb3_cs4=%08x t=%luus fault=0x%lx", ccs ? "PASS" : "FAIL stage=portsc",
	       (unsigned)t_read32(NULL, ph + 0x0c), (unsigned)t_read32(NULL, ph + 0x20), rdy, (unsigned)ps2, ccs, (unsigned)((ps2 >> 5) & 0xf), (unsigned)((ps2 >> 10) & 0xf), (unsigned)a4, step_us(),
	       (unsigned long)T.fault);
}

/* tb off: the root port back to reset (kext disablePortHardware order, without its polls) before the power teardown */
static void pcie_down(unsigned port)
{
	uint64_t pc = pc_base[port - 2];

	if (!pc)
		return;
	set_step("pcie-off");
	pd_down(port);
	w32(pc + 0x108, 0x4000u);
	w32(pc + 0x80, t_read32(NULL, pc + 0x80) & ~1u);
	w32(pc + 0x108, 0xffffffffu);
	w32(pc + 0x100, 0xffffffffu);
	w32(pc + 0x1088, t_read32(NULL, pc + 0x1088) | 1u);
	w32(pc + 0x814, t_read32(NULL, pc + 0x814) & ~1u);
	w32(pc + 0x800, t_read32(NULL, pc + 0x800) & ~1u);
	tw("TBMON off: apciec root port down 804=%08x 1088=%08x 108c=%08x fault=0x%lx", (unsigned)t_read32(NULL, pc + 0x804), (unsigned)t_read32(NULL, pc + 0x1088), (unsigned)t_read32(NULL, pc + 0x108c),
	   (unsigned long)T.fault);
	pc_base[port - 2] = 0;
	pc_ecam[port - 2] = 0;
}

/* ---- tb lstx <port>: the acio LSTX pin to function 1, as macOS enableEmbeddedCPU does right after rc+0x0c (private RE note
 * w3-lstx-wake-data.md: AppleT8101GPIOIC setGPIODirection(2) = (reg & ~0x270) | 0x210). Pin: the acio node's gpio-lstx (first
 * word), controller /arm-io/aop-gpio0 reg 0 (role "AOP"). Volatile; refused when the pin's lock bit (21) is set. ---- */
static void cmd_lstx(unsigned port)
{
	char path[24];
	int trace[8], off;
	u32 len = 0;
	const u32 *g;
	uint64_t base = 0, a;
	uint32_t v, nv;

	if (!port_ok(port, "LSTX"))
		return;
	reset_run();
	set_step("lstx");
	snprintf(path, sizeof path, "/arm-io/acio%u", port - 1);
	off = adt_path_offset(adt, path);
	g = off < 0 ? NULL : adt_getprop(adt, off, "gpio-lstx", &len);
	if (!g || len < 4 || adt_path_offset_trace(adt, "/arm-io/aop-gpio0", trace) < 0 || adt_get_reg(adt, trace, "reg", 0, &base, NULL) < 0) {
		tfinal("TBV LSTX FAIL stage=adt gpio=%d len=%u base=0x%lx", g != NULL, (unsigned)len, (unsigned long)base);
		return;
	}
	a = base + 4ull * (g[0] & 0xff);
	v = t_read32(NULL, a);
	if (T.fault) {
		tfinal("TBV LSTX FAIL stage=read addr=0x%lx", (unsigned long)a);
		return;
	}
	if (v & (1u << 21)) {
		tfinal("TBV LSTX FAIL stage=locked addr=0x%lx val=0x%08x", (unsigned long)a, (unsigned)v);
		return;
	}
	nv = (v & ~0x270u) | 0x210u;
	set_step_tight("lstx"); /* P0 timing: rb = write-to-readback in ns on the held write line */
	t_write32(NULL, a, nv);
	tfinal("TBV LSTX %s pin=0x%x addr=0x%lx before=0x%08x wrote=0x%08x after=0x%08x rc+0c=0x%08x", T.fault ? "FAIL" : "DONE", (unsigned)g[0], (unsigned long)a, (unsigned)v, (unsigned)nv,
	       (unsigned)t_read32(NULL, a), (unsigned)t_read32(NULL, fw_win[port - 2].text + ACIO_RC + 0xc));
}

/* ---- tb phyup <port>: the rest of the macOS ATC PHY CIO bring-up after `tb h3k` (powerup_rst): B ADT tunables, xbar, lane
 * power-up overrides, D: MXWRAP idle control, the PHY CPU start + RTKit boot (hook), 5 ms, UC_TNBL_DONE poll (1 s), PHY reset
 * release (tb_phy_cio_up_after_rst). Orientation from the port controller's Data Status. Volatile; `tb off` runs part B. ---- */
struct phy_cpu {
	unsigned port;
	uint64_t mb, ctl;
	unsigned eps; /* endpoints announced in the roll call (bit = ep, 0..31) */
};
static struct phy_cpu *G_phycpu; /* the D4 hook's target while tb phyup runs (the hooks share one ctx, the phy_ctx) */

static int ph_empty(uint64_t mb)
{
	return !!(t_read32(NULL, mb + 0x114) & (1u << 17));
}

/* next outbox message within `us`: 1 = got one */
static int ph_recv(uint64_t mb, uint32_t us, uint64_t *m0, uint64_t *m1)
{
	u64 end = get_ticks() + (u64)us * mrs(CNTFRQ_EL0) / 1000000u + 1;

	while (!T.fault && ph_empty(mb))
		if (get_ticks() >= end)
			return 0;
	if (T.fault)
		return 0;
	*m0 = read64(mb + 0x830);
	*m1 = read64(mb + 0x838);
	return 1;
}

static void ph_send(uint64_t mb, uint64_t m0, uint64_t m1)
{
	write64(mb + 0x800, m0);
	write64(mb + 0x808, m1);
	tw("TBMON phyup tx: %016lx %016lx t=%luus", (unsigned long)m0, (unsigned long)m1, step_us());
}

/* The PHY CPU firmware's DATA window (atc-phy row 37, 64 KiB SRAM) is dirty after a run and the CPU does not restart from it: the first
 * start of a boot snapshots it (it holds what iBoot left) and a restart restores it first. SRAM keeps its content over the PMGR cycle. */
#define PHY_DATA_MAX 0x10000u
static uint64_t phy_data_snap[PHY_DATA_MAX / 8];
static uint32_t phy_data_len;
static uint64_t phy_data_pa;
static unsigned phy_data_port; /* the port the one snapshot belongs to: another port's SRAM is never overwritten with it */

static int phy_data_window(unsigned port, uint64_t *pa, uint32_t *len)
{
	int tr[8];
	char path[40];

	snprintf(path, sizeof path, "/arm-io/atc-phy%u", port - 1);
	if (adt_path_offset_trace(adt, path, tr) < 0 || adt_row(tr, 37, pa, len))
		return -1;
	if (*len > PHY_DATA_MAX)
		*len = PHY_DATA_MAX;
	return 0;
}

static void phy_data_save(unsigned port)
{
	uint32_t o;

	if (phy_data_len || phy_data_window(port, &phy_data_pa, &phy_data_len))
		return;
	phy_data_port = port;
	for (o = 0; o < phy_data_len; o += 8)
		phy_data_snap[o / 8] = read64(phy_data_pa + o);
	tw("TBMON phyup: firmware DATA snapshot pa=0x%lx len=0x%x", (unsigned long)phy_data_pa, (unsigned)phy_data_len);
}

static void phy_data_restore(unsigned port)
{
	uint32_t o;

	if (port != phy_data_port) {
		tw("TBMON phyup: firmware DATA restore refused, snapshot is port %u, not %u", phy_data_port, port);
		return;
	}

	for (o = 0; o < phy_data_len; o += 8)
		write64(phy_data_pa + o, phy_data_snap[o / 8]);
	tw("TBMON phyup: firmware DATA restored (%u bytes)", (unsigned)phy_data_len);
}

/* D4 hook: PHY CPU run (mailbox +0x114 bit0, control +0x28 = 0x10, as AppleMxWrap start) and the RTKit cold boot in the order
 * the ACIO M3 needed (HELLO ack min = max, roll call, crashlog STARTEP + zero buffer, AP power ON after the IOP power ack). */
static int hook_phy_cpu(void *ctx)
{
	struct phy_cpu *pc = G_phycpu;
	uint64_t m0, m1;
	unsigned k, got_b = 0, sent_on = 0, sent_iop = 0, epmap_done = 0, woken;
	u64 end;

	(void)ctx;
	if (!pc)
		return TB_ERR_INVAL;
	tw("TBMON phyup cpu before: ctl+28=0x%08x +44=0x%08x mb+110=0x%08x +114=0x%08x", (unsigned)t_read32(NULL, pc->ctl + 0x28), (unsigned)t_read32(NULL, pc->ctl + 0x44),
	   (unsigned)t_read32(NULL, pc->mb + 0x110), (unsigned)t_read32(NULL, pc->mb + 0x114));
	for (k = 0; k < 8 && ph_recv(pc->mb, 0, &m0, &m1); k++)
		tw("TBMON phyup stale%u: %016lx %016lx", k, (unsigned long)m0, (unsigned long)m1);
	woken = (t_read32(NULL, pc->ctl + 0x28) & 0x10) != 0;
	if (!woken) {
		if (phy_data_len)
			phy_data_restore(pc->port);
		else
			phy_data_save(pc->port);
	} /* run word already set: a quiesced PHY CPU of an earlier bring-up (fresh boot: 0x2) */
	t_write32(NULL, pc->mb + 0x114, t_read32(NULL, pc->mb + 0x114) | 1u);
	t_write32(NULL, pc->ctl + 0x28, 0x10);
	if (T.fault)
		return TB_ERR_INVAL;
	if (woken) { /* wake the quiesced RTKit: IOP power state ON; its roll call follows */
		ph_send(pc->mb, (6ULL << 52) | 0x20, 0);
		sent_iop = 1;
	}
	end = get_ticks() + 3 * mrs(CNTFRQ_EL0) / 2; /* 1.5 s ceiling for the whole boot */
	for (k = 0; k < 32 && !got_b && get_ticks() < end; k++) {
		unsigned ty, ep;

		if (!ph_recv(pc->mb, epmap_done && !sent_iop ? 200000 : 1000000, &m0, &m1)) {
			if (epmap_done && !sent_iop) { /* no IOP power ack on its own: ask for it (m1n1 order: IOP power state 0x20) */
				ph_send(pc->mb, (6ULL << 52) | 0x20, 0);
				sent_iop = 1;
				continue;
			}
			tw("TBMON phyup rtkit: nothing more (k=%u) t=%luus", k, step_us());
			break;
		}
		ty = (unsigned)(m0 >> 52) & 0xff;
		ep = (unsigned)(m1 & 0xff);
		tw("TBMON phyup rx: %016lx %016lx ep=%u type=0x%x t=%luus", (unsigned long)m0, (unsigned long)m1, ep, ty, step_us());
		if (ep == 0 && ty == 1) {
			unsigned mn = (unsigned)(m0 & 0xffff), mx = (unsigned)((m0 >> 16) & 0xffff), v = mx > 12 ? 12 : mx;

			if (v < mn)
				v = mn;
			ph_send(pc->mb, (2ULL << 52) | ((u64)v << 16) | v, 0);
		} else if (ep == 0 && ty == 8) {
			unsigned base = (unsigned)((m0 >> 32) & 7), last = !!(m0 & (1ULL << 51));

			if (base == 0)
				pc->eps |= (unsigned)m0;
			ph_send(pc->mb, (8ULL << 52) | (m0 & ((1ULL << 51) | (7ULL << 32))) | (last ? 0 : 1), 0);
			if (last) {
				epmap_done = 1;
				if (pc->eps & 2) /* crashlog announced: start it; its buffer request is answered with address 0 */
					ph_send(pc->mb, (5ULL << 52) | (1ULL << 32) | 2, 0);
			}
		} else if (ep == 1 && ty == 1) {
			ph_send(pc->mb, m0 & 0xfffff00000000000ULL, 1);
		} else if (ep == 0 && ty == 7 && !sent_on) {
			if (woken) /* already AP-powered: a second AP power ON is refused by the firmware */
				got_b = sent_on = sent_iop = 1;
			else {
				ph_send(pc->mb, (0xbULL << 52) | 0x20, 0);
				sent_on = sent_iop = 1;
			}
		} else if (ep == 0 && ty == 0xb) {
			got_b = 1;
		}
	}
	tw("TBMON phyup cpu after: eps=0x%x on=%u b=%u ctl+28=0x%08x +44=0x%08x mb+114=0x%08x t=%luus", pc->eps, sent_on, got_b, (unsigned)t_read32(NULL, pc->ctl + 0x28),
	   (unsigned)t_read32(NULL, pc->ctl + 0x44), (unsigned)t_read32(NULL, pc->mb + 0x114), step_us());
	return T.fault ? TB_ERR_INVAL : TB_OK;
}

static void cmd_phyup(unsigned port)
{
	static const char *const tname[TB_TUN_COUNT] = {
		"tunable_ATC0AXI2AF", "tunable_ATC0AXI2AF_WR_DIS", "tunable_ATC0AXI2AF_LOCK_LOCK", "tunable_ATC_FABRIC", "tunable_ATC_COMMON_CFG", "tunable_ATC0AXI2AF_LIOA",
		"tunable_LN0_RX_CFG_TX_OF_RXCLK", "tunable_LN1_RX_CFG_TX_OF_RXCLK", "tunable_LN0_RX_EQ_DFLT", "tunable_LN1_RX_EQ_DFLT", "tunable_AUS40CMN_SHM", "tunable_AUSPLL_CORE",
		"tunable_CIO4PLL_CORE", "tunable_UC_REGS_CIO_DFLT", "tunable_LN0_RX_TOP_CIO_DFLT", "tunable_LN1_RX_TOP_CIO_DFLT", "tunable_LN0_RX_EQ_CIO_DFLT", "tunable_LN1_RX_EQ_CIO_DFLT",
	};
	struct phy_ctx pc;
	struct phy_cpu cpu;
	struct tb_phy_cio_cfg cfg;
	struct tb_phy_cio phy;
	char path[40];
	int trace[8], ctr[8], off, r, flip;
	unsigned i, ntun = 0, nrows = 0;
	uint64_t cpu1;
	uint16_t mx_id;
	uint32_t w[4], top[3];
	const struct tbmon_plat *pl = tbmon_glue_plat();
	uint8_t b[4] = {0};

	if (!port_ok(port, "PHYUP"))
		return;
	reset_run();
	if (!need_state(port, ST_H3K, "PHYUP"))
		return;
	if (phy_cfg(port, &cfg, &cpu1, &mx_id, &pc.mx_ps)) {
		tfinal("TBV PHYUP FAIL step=adt why=phy-rows");
		return;
	}
	snprintf(path, sizeof path, "/arm-io/atc-phy%u", port - 1);
	off = adt_path_offset_trace(adt, path, trace);
	for (i = 0; i < TB_PHY_NROWS; i++)
		if (!adt_row(trace, i, &cfg.row_pa[i], &cfg.row_len[i]))
			nrows++;
	for (i = 0; i < TB_TUN_COUNT; i++) {
		u32 len = 0;
		const u32 *p = adt_getprop(adt, off, tname[i], &len);

		if (p && len >= 12) {
			cfg.tun[i].rec = (const uint32_t *)p;
			cfg.tun[i].n = len / 12;
			ntun++;
		}
	}
	snprintf(path, sizeof path, "/arm-io/acio-phy-cpu%u", port - 1);
	if (adt_path_offset_trace(adt, path, ctr) < 0 || adt_get_reg(adt, ctr, "reg", 0, (u64 *)&cpu.mb, NULL) < 0) {
		tfinal("TBV PHYUP FAIL step=adt why=phy-cpu");
		return;
	}
	cpu.ctl = cpu1;
	cpu.eps = 0;
	cpu.port = port;
	if (!pl || !pl->hpm || !pl->hpm->read_reg || pl->hpm->read_reg(pl->hpm->ctx, port, 0x5f, b, 4)) {
		tfinal("TBV PHYUP FAIL step=hpm");
		return;
	}
	flip = hpm_plug_orientation(hpm_data_status_normalise((uint32_t)b[0] | (uint32_t)b[1] << 8 | (uint32_t)b[2] << 16 | (uint32_t)b[3] << 24, 0)) == 2;
	pc.port = port;
	cfg.hooks.ctx = &pc;
	cfg.hooks.mxwrap_power = hook_mxwrap;
	cfg.hooks.step = hook_step;
	cfg.hooks.mbi_ready = hook_phy_cpu;
	if (tb_phy_cio_init(&phy, &cfg) != TB_OK) {
		tfinal("TBV PHYUP FAIL step=init");
		return;
	}
	if (r39_words(&cfg, "phyup pre", w, 2) || (w[0] & 0x1f) != 0x0b) {
		tfinal("TBV PHYUP FAIL step=pre r39=0x%x (expected 0xb after tb h3k)", (unsigned)w[0]);
		return;
	}
	phy.powerup_done = 1;
	tw("TBMON phyup: port=%u rows=%u tunables=%u flip=%d mb=0x%lx ctl=0x%lx", port, nrows, ntun, flip, (unsigned long)cpu.mb, (unsigned long)cpu.ctl);
	G_phycpu = &cpu;
	r = tb_phy_cio_up_after_rst(&phy, flip);
	G_phycpu = NULL;
	for (i = 0; i < 3; i++)
		top[i] = t_read32(NULL, cfg.row_pa[TB_PHY_ROW_TOP] + (i == 0 ? 0x6c : i == 1 ? 0x78 : 0x260));
	r39_words(&cfg, "phyup post", w, 4);
	if (r || T.fault) {
		tfinal("TBV PHYUP FAIL step=%s r=%d last=0x%08x%s r2+6c=0x%08x +78=0x%08x +260=0x%08x (tb off %u)", phy.fail_step ? phy.fail_step : T.step, r, (unsigned)T.last, T.fault ? " fault" : "",
		       (unsigned)top[0], (unsigned)top[1], (unsigned)top[2], port);
		return;
	}
	tfinal("TBV PHYUP PASS tnbl=%u r2+6c=0x%08x +78=0x%08x +260=0x%08x r39=0x%x flip=%d eps=0x%x (tb off %u)", (unsigned)((top[2] >> 10) & 1), (unsigned)top[0], (unsigned)top[1], (unsigned)top[2],
	       (unsigned)w[0], flip, cpu.eps, port);
}

/* ---- tb phystop <port> <arg> (experiment, volatile): stop the PHY CPU after `tb phyup`. arg low 16 bits = IOP power state sent as
 * MGMT type 6 (0 = none sent); bit 16: then mailbox +0x114 bit0 off; bit 17: then control +0x28 = 0. Logs the replies and the CPU registers. ---- */
static void cmd_phystop(unsigned port)
{
	struct phy_cpu cpu;
	struct tb_phy_cio_cfg cfg;
	char path[40];
	int ctr[8];
	uint64_t cpu1, m0, m1;
	uint16_t mx_id;
	uint64_t mx_ps;
	unsigned st = arg_mask;
	unsigned k;

	if (!port_ok(port, "PHYSTOP"))
		return;
	reset_run();
	if (phy_cfg(port, &cfg, &cpu1, &mx_id, &mx_ps)) {
		tfinal("TBV PHYSTOP FAIL step=adt why=phy-rows");
		return;
	}
	snprintf(path, sizeof path, "/arm-io/acio-phy-cpu%u", port - 1);
	if (adt_path_offset_trace(adt, path, ctr) < 0 || adt_get_reg(adt, ctr, "reg", 0, (u64 *)&cpu.mb, NULL) < 0) {
		tfinal("TBV PHYSTOP FAIL step=adt why=phy-cpu");
		return;
	}
	cpu.ctl = cpu1;
	cpu.port = port;
	tw("TBMON phystop before: ctl+28=0x%08x +44=0x%08x mb+110=0x%08x +114=0x%08x", (unsigned)t_read32(NULL, cpu.ctl + 0x28), (unsigned)t_read32(NULL, cpu.ctl + 0x44),
	   (unsigned)t_read32(NULL, cpu.mb + 0x110), (unsigned)t_read32(NULL, cpu.mb + 0x114));
	if ((st & 0xffff) || (st & (1u << 19))) {
		ph_send(cpu.mb, (6ULL << 52) | (st & 0xffff), 0);
		for (k = 0; k < 8 && ph_recv(cpu.mb, 300000, &m0, &m1); k++)
			tw("TBMON phystop rx: %016lx %016lx t=%luus", (unsigned long)m0, (unsigned long)m1, step_us());
	}
	if (st & (1u << 20)) { /* CIO80 power-down message on the endpoint in bits 31:24 (STARTEP first) */
		unsigned ep = st >> 24;

		ph_send(cpu.mb, (5ULL << 52) | ((uint64_t)ep << 32) | 2, 0);
		for (k = 0; k < 4 && ph_recv(cpu.mb, 100000, &m0, &m1); k++)
			tw("TBMON phystop rx(startep): %016lx %016lx t=%luus", (unsigned long)m0, (unsigned long)m1, step_us());
		ph_send(cpu.mb, 0x0100000000000000ULL, ep);
		for (k = 0; k < 4 && ph_recv(cpu.mb, 300000, &m0, &m1); k++)
			tw("TBMON phystop rx(pd): %016lx %016lx t=%luus", (unsigned long)m0, (unsigned long)m1, step_us());
	}
	if (st & (1u << 16))
		t_write32(NULL, cpu.mb + 0x114, t_read32(NULL, cpu.mb + 0x114) & ~1u);
	if (st & (1u << 17))
		t_write32(NULL, cpu.ctl + 0x28, 0);
	if (st & (1u << 18))
		t_write32(NULL, cpu.ctl + 0x28, 2);
	if (st & (1u << 21))
		t_write32(NULL, cpu.ctl + 0x28, ~0x10u);
	if (st & (1u << 24)) { /* register dump of the CPU control block and the mailbox control words */
		unsigned o, j;

		for (o = 0; o < 0x100; o += 0x20) {
			uint32_t w[8];

			for (j = 0; j < 8; j++)
				w[j] = t_read32(NULL, cpu.ctl + o + 4 * j);
			tw("TBMON phystop dump ctl+%02x: %08x %08x %08x %08x %08x %08x %08x %08x", o, (unsigned)w[0], (unsigned)w[1], (unsigned)w[2], (unsigned)w[3], (unsigned)w[4], (unsigned)w[5],
			   (unsigned)w[6], (unsigned)w[7]);
		}
		for (o = 0x100; o < 0x140; o += 0x20) {
			uint32_t w[8];

			for (j = 0; j < 8; j++)
				w[j] = t_read32(NULL, cpu.mb + o + 4 * j);
			tw("TBMON phystop dump mb+%03x: %08x %08x %08x %08x %08x %08x %08x %08x", o, (unsigned)w[0], (unsigned)w[1], (unsigned)w[2], (unsigned)w[3], (unsigned)w[4], (unsigned)w[5],
			   (unsigned)w[6], (unsigned)w[7]);
		}
	}
	if (st & (1u << 25)) { /* first words and a 64-bit sum of the first 64 KiB of the firmware windows (atc-phy rows 36 and 37) */
		int tr[8], r;

		snprintf(path, sizeof path, "/arm-io/atc-phy%u", port - 1);
		if (adt_path_offset_trace(adt, path, tr) >= 0)
			for (r = 36; r <= 37; r++) {
				uint64_t pa, sum = 0;
				uint32_t len, o;

				if (adt_row(tr, (unsigned)r, &pa, &len))
					continue;
				for (o = 0; o < 0x10000 && o < len; o += 8)
					sum += read64(pa + o);
				tw("TBMON phystop fw row%d pa=0x%lx len=0x%x w0=0x%08x w1=0x%08x sum64k=0x%016lx", r, (unsigned long)pa, (unsigned)len, (unsigned)t_read32(NULL, pa),
				   (unsigned)t_read32(NULL, pa + 4), (unsigned long)sum);
			}
	}
	if ((st & (1u << 27)) && phy_data_len)
		phy_data_restore(port);
	if (st & (1u << 22)) { /* PHYMXWRAP PS target off, as macOS partB step S1 does; log the word until it settles */
		uint32_t v = 0;

		if (!tbmon_glue_rd32(mx_ps, &v)) {
			t_write32(NULL, mx_ps, v & ~0xfu);
			for (k = 0; k < 100; k++) {
				u64 e = get_ticks() + mrs(CNTFRQ_EL0) / 1000;

				while (get_ticks() < e)
					;
				if (tbmon_glue_rd32(mx_ps, &v) || !(v & 0xf0))
					break;
			}
		}
		tw("TBMON phystop: PHYMXWRAP ps=0x%08x after off (%u ms)%s", (unsigned)v, k, T.fault ? " fault" : "");
	}
	if (st & (1u << 23)) { /* and back on */
		uint32_t v = 0;

		if (!tbmon_glue_rd32(mx_ps, &v)) {
			t_write32(NULL, mx_ps, v | 0xfu);
			for (k = 0; k < 100; k++) {
				u64 e = get_ticks() + mrs(CNTFRQ_EL0) / 1000;

				while (get_ticks() < e)
					;
				if (tbmon_glue_rd32(mx_ps, &v) || (v & 0xf0) == 0xf0)
					break;
			}
		}
		tw("TBMON phystop: PHYMXWRAP ps=0x%08x after on (%u ms)%s", (unsigned)v, k, T.fault ? " fault" : "");
	}
	if ((st & (1u << 22)) && !(st & (1u << 23))) { /* the CPU block is unreadable while the domain is off */
		tfinal("TBV PHYSTOP DONE domain-off");
		return;
	}
	tfinal("TBV PHYSTOP DONE ctl+28=0x%08x +44=0x%08x mb+110=0x%08x +114=0x%08x%s", (unsigned)t_read32(NULL, cpu.ctl + 0x28), (unsigned)t_read32(NULL, cpu.ctl + 0x44),
	       (unsigned)t_read32(NULL, cpu.mb + 0x110), (unsigned)t_read32(NULL, cpu.mb + 0x114), T.fault ? " fault" : "");
}

#ifdef USB_SS_DIRECT
/* ---- tb ss <port> [flags] (USB_SS_DIRECT=1): the direct-port USB3 SuperSpeed path, macOS order (private RE tb5-wave6/C-usb-ss.md):
 * flags 0     the ATC PHY in USB3 mode after `tb h3k`: aciophy_phy_init(4, flip) = tb_phy_usb3_up_after_rst (PHY CPU start + RTKit boot by
 *             the tb phyup hook). Undone by `tb off`.
 * flags 1     read only: pipehandler, cfg+0x28, PORTSC of both root ports, GUSB3PIPECTL, R39 (R2 once the PHY is powered), HPM data status.
 * flags 2     pipehandler dummy -> USB3 (0x10) with the lock handshake and the PIPE BIST override (setUSB3Mode hot form), PIPE_PHY_READY,
 *             then PORTSC of the SS root port: CCS or a link state change (ceiling 1 s). Needs flags 0 on the port first.
 * flags 4     with 2: no BIST override. flags 8 with 2: clear GUSB3PIPECTL SUSPHY (bit 17) first (macOS clears it in its state-4 arm).
 * flags 0x10  pipehandler back to the dummy (0x42, NON_SELECTED NPD 2 | NATIVE_RESET): the exit path of flags 2.
 * Volatile register writes only; port 1 refused. ---- */
#define ST_SSPHY 32u /* tb ss flags 0 passed on the port (cleared by tb off with the other st_of bits) */
#define SS_SNAP 0x1u
#define SS_PIPE 0x2u
#define SS_NOBIST 0x4u
#define SS_SUSPHY 0x8u
#define SS_DUMMY 0x10u
#define GUSB3PIPECTL 0xc2c0u

/* guarded write and poll without a trace line per access (the monitor reply is short); faults and poll timeouts are still logged */
static void tq_write32(void *ctx, uint64_t a, uint32_t v)
{
	(void)ctx;
	if (T.fault)
		return;
	if (tbmon_glue_wr32(a, v)) {
		T.fault = a;
		tw("TBMON %s: write fault addr=0x%lx", T.step, (unsigned long)a);
	}
}

static int tq_poll32(void *ctx, uint64_t a, uint32_t mask, uint32_t want, uint32_t timeout_us)
{
	u64 end = get_ticks() + (u64)timeout_us * mrs(CNTFRQ_EL0) / 1000000u + 1;
	uint32_t v;

	(void)ctx;
	for (;;) {
		if (T.fault || tbmon_glue_rd32(a, &v)) {
			if (!T.fault)
				T.fault = a;
			return TB_ERR_TIMEOUT;
		}
		T.last = v;
		if ((v & mask) == want)
			return TB_OK;
		if (get_ticks() >= end)
			break;
	}
	tw("TBMON ss %s: 0x%lx mask=0x%x want=0x%x val=0x%08x timeout %uus", T.step, (unsigned long)a, (unsigned)mask, (unsigned)want, (unsigned)v, (unsigned)timeout_us);
	return TB_ERR_TIMEOUT;
}

static const struct tb_ops g_ops_q = {
	.read32 = t_read32, .write32 = tq_write32, .poll32 = tq_poll32, .delay_us = t_delay_us, .alloc = t_alloc, .free = t_free, .log = t_log,
};

struct ss_regs {
	uint64_t xh, op, cfg, ph, r39, r2, bist;
};

static int ss_regs(unsigned port, struct ss_regs *s)
{
	char path[32];
	int tr[8];
	u64 dummy;

	memset(s, 0, sizeof *s);
	snprintf(path, sizeof path, "/arm-io/usb-drd%u", port - 1);
	if (adt_path_offset_trace(adt, path, tr) < 0 || adt_get_reg(adt, tr, "reg", 0, &s->xh, NULL) || adt_get_reg(adt, tr, "reg", 1, &s->cfg, NULL) ||
	    adt_get_reg(adt, tr, "reg", 3, &s->ph, NULL))
		return -1;
	snprintf(path, sizeof path, "/arm-io/atc-phy%u", port - 1);
	if (adt_path_offset_trace(adt, path, tr) < 0 || adt_get_reg(adt, tr, "reg", TB_PHY_ROW_CFG, &s->r39, &dummy) ||
	    adt_get_reg(adt, tr, "reg", TB_PHY_ROW_TOP, &s->r2, &dummy) || adt_get_reg(adt, tr, "reg", TB_PHY_ROW_BIST, &s->bist, &dummy))
		return -2;
	s->op = s->xh + (t_read32(NULL, s->xh) & 0xff);
	return T.fault ? -3 : 0;
}

/* HPM 0x5f (data status), normalised; -1 when the read fails */
static int ss_hpm(unsigned port, uint32_t *n)
{
	const struct tbmon_plat *pl = tbmon_glue_plat();
	uint8_t b[4] = {0};

	if (!pl || !pl->hpm || !pl->hpm->read_reg || pl->hpm->read_reg(pl->hpm->ctx, port, 0x5f, b, 4))
		return -1;
	*n = hpm_data_status_normalise((uint32_t)b[0] | (uint32_t)b[1] << 8 | (uint32_t)b[2] << 16 | (uint32_t)b[3] << 24, 0);
	return 0;
}

static void ss_snap(unsigned port, const struct ss_regs *s, const char *tag)
{
	uint32_t ph[7], r2[3] = {0}, i;
	static const uint8_t po[7] = {0x00, 0x04, 0x0c, 0x10, 0x14, 0x1c, 0x20};

	for (i = 0; i < 7; i++)
		ph[i] = t_read32(NULL, s->ph + po[i]);
	tw("TBMON ss %s: ph ovr=%x val=%x mux=%x req=%x ack=%x aon=%x ns=%x cfg28=%08x", tag, (unsigned)ph[0], (unsigned)ph[1], (unsigned)ph[2], (unsigned)ph[3], (unsigned)ph[4],
	   (unsigned)ph[5], (unsigned)ph[6], (unsigned)t_read32(NULL, s->cfg + USB_SS_CFG_PIPE_READY));
	if (st_of[port - 2] & ST_H3K) /* row 2 is readable only after powerup_rst */
		for (i = 0; i < 3; i++)
			r2[i] = t_read32(NULL, s->r2 + (i == 0 ? 0x6c : i == 1 ? 0x78 : 0x260));
	tw("TBMON ss %s: usbcmd=%08x usbsts=%08x portsc1=%08x portsc2=%08x pipectl=%08x r39=%x/%x/%x r2 6c=%08x 78=%08x 260=%08x", tag, (unsigned)t_read32(NULL, s->op),
	   (unsigned)t_read32(NULL, s->op + 4), (unsigned)t_read32(NULL, s->op + 0x400), (unsigned)t_read32(NULL, s->op + 0x410), (unsigned)t_read32(NULL, s->xh + GUSB3PIPECTL),
	   (unsigned)t_read32(NULL, s->r39), (unsigned)t_read32(NULL, s->r39 + 4), (unsigned)t_read32(NULL, s->r39 + 8), (unsigned)r2[0], (unsigned)r2[1], (unsigned)r2[2]);
}

static void ss_phy(unsigned port)
{
	static const char *const tname[TB_TUN_COUNT] = {
		"tunable_ATC0AXI2AF", "tunable_ATC0AXI2AF_WR_DIS", "tunable_ATC0AXI2AF_LOCK_LOCK", "tunable_ATC_FABRIC", "tunable_ATC_COMMON_CFG", "tunable_ATC0AXI2AF_LIOA",
		"tunable_LN0_RX_CFG_TX_OF_RXCLK", "tunable_LN1_RX_CFG_TX_OF_RXCLK", "tunable_LN0_RX_EQ_DFLT", "tunable_LN1_RX_EQ_DFLT", "tunable_AUS40CMN_SHM", "tunable_AUSPLL_CORE",
		"tunable_CIO4PLL_CORE", "tunable_UC_REGS_CIO_DFLT", "tunable_LN0_RX_TOP_CIO_DFLT", "tunable_LN1_RX_TOP_CIO_DFLT", "tunable_LN0_RX_EQ_CIO_DFLT", "tunable_LN1_RX_EQ_CIO_DFLT",
	};
	struct phy_ctx pc;
	struct phy_cpu cpu;
	struct tb_phy_cio_cfg cfg;
	struct tb_phy_cio phy;
	char path[40];
	int trace[8], ctr[8], off, r, flip;
	unsigned i, ntun = 0, tmask = 0;
	uint64_t cpu1;
	uint16_t mx_id;
	uint32_t w[4], top[3], n = 0;

	if (!need_state(port, ST_H3K, "SSPHY"))
		return;
	if (phy_cfg(port, &cfg, &cpu1, &mx_id, &pc.mx_ps)) {
		tfinal("TBV SSPHY FAIL step=adt why=phy-rows");
		return;
	}
	cfg.ops = &g_ops_q;
	snprintf(path, sizeof path, "/arm-io/atc-phy%u", port - 1);
	off = adt_path_offset_trace(adt, path, trace);
	for (i = 0; i < TB_PHY_NROWS; i++)
		(void)adt_row(trace, i, &cfg.row_pa[i], &cfg.row_len[i]);
	for (i = 0; i <= TB_TUN_CIO4PLL_CORE; i++) { /* mode 4 uses slots 0..12 only */
		u32 len = 0;
		const u32 *p = adt_getprop(adt, off, tname[i], &len);

		if (p && len >= 12) {
			cfg.tun[i].rec = (const uint32_t *)p;
			cfg.tun[i].n = len / 12;
			ntun++;
			tmask |= 1u << i;
		}
	}
	snprintf(path, sizeof path, "/arm-io/acio-phy-cpu%u", port - 1);
	if (adt_path_offset_trace(adt, path, ctr) < 0 || adt_get_reg(adt, ctr, "reg", 0, (u64 *)&cpu.mb, NULL) < 0) {
		tfinal("TBV SSPHY FAIL step=adt why=phy-cpu");
		return;
	}
	cpu.ctl = cpu1;
	cpu.eps = 0;
	if (ss_hpm(port, &n)) {
		tfinal("TBV SSPHY FAIL step=hpm");
		return;
	}
	flip = hpm_plug_orientation(n) == 2;
	pc.port = port;
	cfg.hooks.ctx = &pc;
	cfg.hooks.mxwrap_power = hook_mxwrap;
	cfg.hooks.step = hook_step;
	cfg.hooks.mbi_ready = hook_phy_cpu;
	if (tb_phy_cio_init(&phy, &cfg) != TB_OK) {
		tfinal("TBV SSPHY FAIL step=init");
		return;
	}
	if (r39_words(&cfg, "ssphy pre", w, 2) || (w[0] & 0x1f) != 0x0b) {
		tfinal("TBV SSPHY FAIL step=pre r39=0x%x (expected 0xb after tb h3k)", (unsigned)w[0]);
		return;
	}
	phy.powerup_done = 1;
	tw("TBMON ssphy: port=%u tunables=%u mask=0x%x hpm5f=0x%x flip=%d mb=0x%lx", port, ntun, tmask, (unsigned)n, flip, (unsigned long)cpu.mb);
	G_phycpu = &cpu;
	r = tb_phy_usb3_up_after_rst(&phy, flip);
	G_phycpu = NULL;
	for (i = 0; i < 3; i++)
		top[i] = t_read32(NULL, cfg.row_pa[TB_PHY_ROW_TOP] + (i == 0 ? 0x6c : i == 1 ? 0x78 : 0x260));
	r39_words(&cfg, "ssphy post", w, 4);
	if (r || T.fault) {
		tfinal("TBV SSPHY FAIL step=%s r=%d last=0x%08x%s r2+6c=0x%08x +78=0x%08x +260=0x%08x (tb off %u)", phy.fail_step ? phy.fail_step : T.step, r, (unsigned)T.last,
		       T.fault ? " fault" : "", (unsigned)top[0], (unsigned)top[1], (unsigned)top[2], port);
		return;
	}
	st_of[port - 2] |= ST_SSPHY;
	tfinal("TBV SSPHY PASS mode=4 tnbl=%u r2+6c=0x%08x +78=0x%08x +260=0x%08x r39=0x%x/0x%x flip=%d eps=0x%x (tb off %u)", (unsigned)((top[2] >> 10) & 1), (unsigned)top[0],
	       (unsigned)top[1], (unsigned)top[2], (unsigned)w[0], (unsigned)w[2], flip, cpu.eps, port);
}

static void cmd_ss(unsigned port)
{
	struct ss_regs s;
	struct usb_ss_pipe p;
	struct usb_ss_pipe_res res;
	unsigned fl = arg_mask, ccs = 0, pls0, pls;
	uint32_t ps2, n = 0, pc;
	u64 end;
	int r;

	if (!port_ok(port, "SS"))
		return;
	reset_run();
	set_step("ss");
	if (!(fl & (SS_SNAP | SS_PIPE | SS_DUMMY))) {
		ss_phy(port);
		return;
	}
	if (ss_regs(port, &s)) {
		tfinal("TBV SS FAIL stage=adt fault=0x%lx", (unsigned long)T.fault);
		return;
	}
	if (fl & SS_SNAP) {
		r = ss_hpm(port, &n);
		ss_snap(port, &s, "snap");
		ps2 = t_read32(NULL, s.op + 0x410);
		tfinal("TBV SSSNAP port=%u hpm5f=%s0x%x conn=%u usb3=%u flip=%u mux=0x%x portsc2=0x%08x pls=%u ccs=%u st=0x%x fault=0x%lx", port, r ? "err:" : "", (unsigned)n,
		       !!(n & HPM_N_CONNECTED), !!(n & HPM_N_USB3), !!(n & HPM_N_FLIPPED), (unsigned)t_read32(NULL, s.ph + USB_SS_PH_MUX), (unsigned)ps2, (unsigned)((ps2 >> 5) & 0xf),
		       (unsigned)(ps2 & 1), (unsigned)st_of[port - 2], (unsigned long)T.fault);
		return;
	}
	p.ops = &g_ops_q;
	p.ph = s.ph;
	p.cfg = s.cfg;
	p.bist = 0;
	if (fl & SS_DUMMY) {
		set_step("ss-dummy");
		r = usb_ss_pipe_to_dummy(&p, &res);
		tfinal("TBV SSDUMMY %s mux=0x%x ns=0x%x lock_to=%u unlock_to=%u cfg28=%08x portsc2=%08x fault=0x%lx", r || T.fault ? "FAIL" : "PASS", (unsigned)res.mux, (unsigned)res.ns,
		       res.lock_to, res.unlock_to, (unsigned)res.cfg28, (unsigned)t_read32(NULL, s.op + 0x410), (unsigned long)T.fault);
		return;
	}
	if (!need_state(port, ST_SSPHY, "SS"))
		return;
	if (!(fl & SS_NOBIST))
		p.bist = s.bist;
	ss_snap(port, &s, "pre");
	if (fl & SS_SUSPHY) {
		set_step("ss-susphy");
		tq_write32(NULL, s.xh + GUSB3PIPECTL, t_read32(NULL, s.xh + GUSB3PIPECTL) & ~(1u << 17));
	}
	set_step("ss-pipe");
	pls0 = (t_read32(NULL, s.op + 0x410) >> 5) & 0xf;
	r = usb_ss_pipe_to_usb3(&p, &res);
	tw("TBMON ss pipe: r=%d ack_pre=%x ack=%x lock_to=%u ns=%x ns_to=%u bist=%u bist_to=%u unlock_to=%u mux=%x ready=%u cfg28=%08x t=%luus", r, (unsigned)res.ack_pre,
	   (unsigned)res.ack_lock, res.lock_to, (unsigned)res.ns, res.ns_to, p.bist != 0, res.bist_to, res.unlock_to, (unsigned)res.mux, res.ready, (unsigned)res.cfg28, step_us());
	if (r == TB_ERR_INVAL) {
		tfinal("TBV SS FAIL stage=state aon=0x%x (the drd controller must run) fault=0x%lx", (unsigned)t_read32(NULL, s.ph + USB_SS_PH_AON), (unsigned long)T.fault);
		return;
	}
	end = get_ticks() + mrs(CNTFRQ_EL0); /* 1 s: a connection (CCS) or a link state that leaves the one it had before the switch */
	do {
		ps2 = t_read32(NULL, s.op + 0x410);
		pls = (ps2 >> 5) & 0xf;
		if ((ps2 & 1u) || pls != pls0) {
			ccs = ps2 & 1u;
			break;
		}
		udelay(1000); /* poll interval of a bounded wait (ceiling `end`) */
	} while (get_ticks() < end && !T.fault);
	if (ccs) { /* a connection: let the link finish training (U0 or a final state), same ceiling */
		end = get_ticks() + mrs(CNTFRQ_EL0);
		do {
			ps2 = t_read32(NULL, s.op + 0x410);
			pls = (ps2 >> 5) & 0xf;
			if (pls == 0 || !(ps2 & 1u))
				break;
			udelay(1000); /* poll interval of a bounded wait (ceiling `end`) */
		} while (get_ticks() < end && !T.fault);
	}
	ss_snap(port, &s, "post");
	pc = t_read32(NULL, s.xh + GUSB3PIPECTL);
	tfinal("TBV SS %s mux=0x%x ready=%u portsc2=0x%08x ccs=%u pls=%u(was %u) speed=%u pipectl=0x%08x bist_to=%u t=%luus fault=0x%lx", T.fault ? "FAIL stage=fault"
	       : (ps2 & 1u) && pls == 0 ? "PASS" : res.mux == USB_SS_PIPE_MUX_USB3 && pls == 5 && !(ps2 & 1u) ? "RXDETECT (pipe=usb3; an SS device is needed for U0)" : "FAIL stage=link",
	       (unsigned)res.mux, res.ready, (unsigned)ps2, (unsigned)(ps2 & 1u), pls, pls0, (unsigned)((ps2 >> 10) & 0xf), (unsigned)pc, res.bist_to, step_us(), (unsigned long)T.fault);
}
#endif /* USB_SS_DIRECT */

/* ---- entry ---- */
#ifdef TB_DP_VIDEO
/* ---- state the DP video verbs (tbmon_dp.c) read: no access of their own here ---- */
unsigned tbmon_w_steps(unsigned port)
{
	return (port == 2 || port == 3) ? st_of[port - 2] : 0;
}

int tbmon_w_dpaux_ran(unsigned port)
{
	return (port == 2 || port == 3) ? dpaux_ran[port - 2] : 0;
}

struct obcm_enum *tbmon_w_enum(unsigned port)
{
	return (port == 2 || port == 3) && en_valid[port - 2] && EN.c == &H5[port - 2] ? en_e : NULL;
}

void tbmon_w_drain(void)
{
	en_drain();
}

int tbmon_w_dp_tunnel(unsigned port, unsigned *ha, uint32_t *in_cs2)
{
	unsigned id, a;
	uint32_t v = 0;

	*ha = 0;
	*in_cs2 = 0;
	if (!tbmon_w_enum(port) || !en_t || port_of_tun != port)
		return 0;
	/* the host router's first DP IN is the one atc1-dpin0 serves (tb tun 204); only an active DP tunnel from that adapter counts */
	a = en_adp_of(&en_e->rt[0], OBCM_ADP_DP_IN);
	for (id = 0; a && id < OBCM_TUN_MAX; id++) {
		struct obcm_tunnel *tn = obcm_tun_get(en_t, id);

		if (tn && tn->used && tn->active && tn->kind == OBCM_TUN_DP && tn->host_adp == a)
			break;
	}
	if (!a || id == OBCM_TUN_MAX)
		return 0;
	en_drain();
	if (!a || en_adp_rd(0, a, 2, 1, &v))
		return 0;
	*ha = a;
	*in_cs2 = v;
	return (v & EN_DP_HPD) ? 1 : 0;
}
#endif

static int is_sp(char c)
{
	return c == ' ' || c == '\t';
}

/* "<verb> <port>": the verb h3 / h4a / off and one decimal port. */
#include "tbmon_dmsi.inc"
#include "tbmon_tdart.inc"

static int parse(const char *t, const char **verb, unsigned *vlen, unsigned *port)
{
	const char *c = t;
	unsigned nd = 0, p = 0;

	*verb = c;
	while (*c && !is_sp(*c))
		c++;
	*vlen = (unsigned)(c - *verb);
	while (is_sp(*c))
		c++;
	for (; *c >= '0' && *c <= '9' && nd < 3; c++, nd++)
		p = p * 10 + (unsigned)(*c - '0');
	while (is_sp(*c))
		c++;
	if (!nd)
		return -1;
	arg_mask = 0;
	for (; (*c >= '0' && *c <= '9') || (*c >= 'a' && *c <= 'f'); c++)
		arg_mask = arg_mask * 16 + (unsigned)(*c <= '9' ? *c - '0' : *c - 'a' + 10);
	while (is_sp(*c))
		c++;
	if (*c)
		return -1;
	*port = p;
	return 0;
}

static int verb_is(const char *v, unsigned n, const char *name)
{
	return strlen(name) == n && !strncmp(v, name, n);
}

int tbmon_w_is_cmd(const char *text)
{
	const char *c = text;
	unsigned n = 0;

	while (c[n] && !is_sp(c[n]))
		n++;
	if ((n == 4 && c[0] == 'h' && c[1] == '5' && c[2] == 'v') || (n == 5 && c[0] == 'h' && c[1] == '5' && c[2] == 'x'))
		return 1;
	return verb_is(c, n, "h3") || verb_is(c, n, "h3k") || verb_is(c, n, "h4a") || verb_is(c, n, "h4p") || verb_is(c, n, "rcfg") || verb_is(c, n, "h4b") || verb_is(c, n, "h5") || verb_is(c, n, "m3up") || verb_is(c, n, "m3fast") || verb_is(c, n, "m3dump") || verb_is(c, n, "m3sram") || verb_is(c, n, "m3log") || verb_is(c, n, "ring0") || verb_is(c, n, "ring0raw") || verb_is(c, n, "enum") || verb_is(c, n, "phyup") || verb_is(c, n, "phystop") || verb_is(c, n, "lstx") || verb_is(c, n, "route") || verb_is(c, n, "csv") || verb_is(c, n, "csr") || verb_is(c, n, "csw") || verb_is(c, n, "tun") || verb_is(c, n, "pcie") || verb_is(c, n, "pcidev") || verb_is(c, n, "dxhci") || verb_is(c, n, "dnic") || verb_is(c, n, "dmsi") || verb_is(c, n, "tdart") || verb_is(c, n, "p0chk") || verb_is(c, n, "dpaux") || verb_is(c, n, "u3mux") ||
#ifdef USB_SS_DIRECT
	       verb_is(c, n, "ss") ||
#endif
	       verb_is(c, n, "off");
}

int tbmon_w_run(const char *text, char *out, size_t cap)
{
	const char *verb;
	unsigned vlen, port;

	o_begin(out, cap);
	if (parse(text, &verb, &vlen, &port)) {
		tfinal("tb: usage: tb h3|h3k|h4a|h4p|rcfg|h4b|h5|off <port 2|3>");
		return -22;
	}
	if (verb_is(verb, vlen, "off"))
		SL.on = 0; /* syslog ends before the domains go down (no mailbox access after) */
	sl_pump();
	if (vlen == 4 && verb[0] == 'h' && verb[1] == '5' && verb[2] == 'v') {
		h5_var = verb[3] >= 'a' ? (unsigned)(verb[3] - 'a') + 10 : (unsigned)(verb[3] - '0');
		cmd_h5(port);
	} else if (vlen == 5 && verb[0] == 'h' && verb[1] == '5' && verb[2] == 'x') { /* h5xNN: NN two hex digits = bit mask */
		unsigned a = verb[3] >= 'a' ? verb[3] - 'a' + 10 : verb[3] - '0', b = verb[4] >= 'a' ? verb[4] - 'a' + 10 : verb[4] - '0';

		h5_var = a * 16 + b;
		cmd_h5(port);
	} else if (verb_is(verb, vlen, "h3"))
		cmd_h3(port, 0);
	else if (verb_is(verb, vlen, "h3k"))
		cmd_h3(port, 1);
	else if (verb_is(verb, vlen, "rcfg"))
		cmd_rcfg(port);
	else if (verb_is(verb, vlen, "h4b"))
		cmd_h4b(port);
	else if (verb_is(verb, vlen, "h5")) {
		h5_var = H5V_RAW; /* bit 30 raw on both ring-0 controls: without it no reply (tb5-deep-6/7 vs deep-8/9/10) */
		cmd_h5(port);
	}
	else if (verb_is(verb, vlen, "m3up"))
		cmd_m3up(port);
	else if (verb_is(verb, vlen, "m3fast"))
		cmd_m3fast(port);
	else if (verb_is(verb, vlen, "m3dump"))
		cmd_m3dump(port);
	else if (verb_is(verb, vlen, "m3sram"))
		cmd_m3sram(port);
	else if (verb_is(verb, vlen, "m3log"))
		cmd_m3log(port);
	else if (verb_is(verb, vlen, "ring0") || verb_is(verb, vlen, "ring0raw")) {
		h5_ring0 = 1;
		h5_var = 1u | H5V_RAW; /* ring0raw kept as an alias */
		cmd_h5(port);
		h5_ring0 = 0;
	} else if (verb_is(verb, vlen, "enum"))
		cmd_enum(port);
	else if (verb_is(verb, vlen, "lstx"))
		cmd_lstx(port);
	else if (verb_is(verb, vlen, "phyup"))
		cmd_phyup(port);
	else if (verb_is(verb, vlen, "phystop"))
		cmd_phystop(port);
	else if (verb_is(verb, vlen, "route")) {
		cs_route = arg_mask;
		tfinal("TBV ROUTE 0x%lx", (unsigned long)cs_route);
	} else if (verb_is(verb, vlen, "csv")) {
		cs_val = arg_mask;
		tfinal("TBV CSV 0x%08x", (unsigned)cs_val);
	} else if (verb_is(verb, vlen, "csr"))
		cmd_cs(port, 0);
	else if (verb_is(verb, vlen, "csw"))
		cmd_cs(port, 1);
	else if (verb_is(verb, vlen, "tun"))
		cmd_tun(port);
	else if (verb_is(verb, vlen, "pcie"))
		cmd_pcie(port);
	else if (verb_is(verb, vlen, "pcidev"))
		cmd_pcidev(port);
	else if (verb_is(verb, vlen, "dxhci"))
		cmd_dxhci(port);
	else if (verb_is(verb, vlen, "dnic"))
		cmd_dnic(port);
	else if (verb_is(verb, vlen, "dmsi"))
		cmd_dmsi(port);
	else if (verb_is(verb, vlen, "tdart"))
		cmd_tdart(port);
	else if (verb_is(verb, vlen, "p0chk"))
		cmd_p0chk(port);
	else if (verb_is(verb, vlen, "dpaux"))
		cmd_dpaux(port);
	else if (verb_is(verb, vlen, "u3mux"))
		cmd_u3mux(port);
#ifdef USB_SS_DIRECT
	else if (verb_is(verb, vlen, "ss"))
		cmd_ss(port);
#endif
	else if (verb_is(verb, vlen, "h4a"))
		cmd_h4a(port, 0);
	else if (verb_is(verb, vlen, "h4p"))
		cmd_h4a(port, 1);
	else
		cmd_off(port);
	sl_pump();
	if (O.dropped)
		tfinal("TBMON: %u trace lines dropped (reply buffer)", O.dropped);
	return 0;
}
