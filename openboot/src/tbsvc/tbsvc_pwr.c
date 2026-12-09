/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* tbsvc_pwr.c: the TB_PWR ABI core and order rules (see tbsvc_pwr.h). Pure C99: register access, clock and lock come through
 * struct tbsvc_pwr_hw; no print, no allocation, no wait outside the budget (park_all excepted, see the header). */
#include "tbsvc_pwr.h"

#define RCFG_EDGE_P2 0x4u /* port 2: write 0x4, busy 0x8 (PROVEN, tb5-w6a-3 and P0) */
#define RCFG_BUSY_P2 0x8u
#define RCFG_EDGE_P3 0x10u /* port 3: INFERRED (2n rule of cio_reconfig), refused unless edge_port3 */
#define RCFG_BUSY_P3 0x20u
#define ACT(v) (((v) >> 4) & 0xfu)

static void copy_tab(struct tbp_port *dst, const struct tbp_port *src, unsigned port)
{
	const unsigned char *s = (const unsigned char *)src;
	unsigned char *d = (unsigned char *)dst;
	unsigned i;

	if (!src) {
		for (i = 0; i < sizeof *dst; i++)
			d[i] = 0;
		dst->port = port;
		dst->why = TBP_W_ARG;
		return;
	}
	for (i = 0; i < sizeof *dst; i++)
		d[i] = s[i];
}

void tbsvc_pwr_init(struct tbsvc_pwr *pw, const struct tbsvc_pwr_hw *hw, uint64_t reconfig_pa, const struct tbp_port *t2,
		    const struct tbp_port *t3)
{
	unsigned char *z = (unsigned char *)pw;
	unsigned i;

	for (i = 0; i < sizeof *pw; i++)
		z[i] = 0;
	pw->hw = hw;
	pw->reconfig_pa = reconfig_pa;
	copy_tab(&pw->p[0].tab, t2, 2);
	copy_tab(&pw->p[1].tab, t3, 3);
	tbe_share_init(&pw->share);
	for (i = 0; i < 2; i++) {
		struct tbsvc_pwr_port *P = &pw->p[i];

		tbe_init(&P->eng, &P->tab);
		P->avail = P->tab.why == TBP_OK && P->tab.port == i + 2;
		if (P->avail && tbe_share_attach(&pw->share, &P->eng)) { /* only an available port can hold the shared parent */
			P->avail = 0;
			P->tab.why = TBP_W_FULL;
		}
	}
}

uint32_t tbsvc_pwr_state(const struct tbsvc_pwr *pw, unsigned port)
{
	const struct tbsvc_pwr_port *P;
	uint32_t st;

	if (port < 2 || port > 3)
		return 0;
	P = &pw->p[port - 2];
	st = P->avail ? (uint32_t)tbe_acio_state(&P->eng) : 0;
	if (P->edge_written)
		st |= TBPWR_ST_EDGE_WRITTEN;
	if (P->edge_done)
		st |= TBPWR_ST_EDGE_DONE;
	st |= (uint32_t)(P->lstx & 3u) << TBPWR_ST_LSTX_SHIFT;
	if (P->avail && tbe_pending(&P->eng))
		st |= TBPWR_ST_PENDING;
	if (P->avail)
		st |= TBPWR_ST_AVAIL;
	if (P->phy_on)
		st |= TBPWR_ST_PHY_ON;
	st |= (uint32_t)P->last_err << TBPWR_ST_ERR_SHIFT;
	st |= (uint32_t)(P->tab.why & 0xff) << TBPWR_ST_WHY_SHIFT;
	return st;
}

struct call {
	struct tbsvc_pwr *pw;
	const struct tbsvc_pwr_hw *hw;
	struct tbsvc_pwr_port *P;
	unsigned port;
	uint64_t t0, deadline;
	uint32_t raw[3];
	uint32_t rv[TBP_MAXDEV]; /* the words the launch re-check read in this call (bit per device in rmask): QUERY reuses them */
	uint32_t rmask;
	uint32_t nrd, rd_max;    /* reads of this call through rd() and the slowest one (ticks, address): QUERY's trace entry */
	uint64_t rd_max_pa;
};

static uint64_t now(const struct call *c) { return c->hw->io.now(c->hw->io.ctx); }
/* an access to pa fits before the deadline at its worst-case cost (tbe_hw.cost) */
static int in_time(const struct call *c, uint64_t pa)
{
	uint64_t need = c->hw->io.cost ? c->hw->io.cost(c->hw->io.ctx, pa) : 0;

	return now(c) + need < c->deadline;
}
static uint32_t rd(struct call *c, uint64_t pa)
{
	uint64_t t = now(c);
	uint32_t v = c->hw->io.rd(c->hw->io.ctx, pa);
	uint32_t dt = (uint32_t)(now(c) - t);

	c->nrd++;
	if (dt > c->rd_max) {
		c->rd_max = dt;
		c->rd_max_pa = pa;
	}
	return v;
}
static void wr(const struct call *c, uint64_t pa, uint32_t v) { c->hw->io.wr(c->hw->io.ctx, pa, v); }

/* One PHY gate: *b = its low byte (0xff for a virtual record or an absent slot), *on = reads ACTUAL f (a virtual record counts as on,
 * an absent slot as off). The read also feeds the engine's view of the gate (tbe_note), which it never writes. A word the launch
 * re-check read in this call is not read again. 0, or -1 when the call budget is gone (nothing read). */
static int gate(struct call *c, int ix, uint32_t *b, int *on)
{
	uint32_t v;

	*b = 0xffu;
	*on = 0;
	if (ix < 0)
		return 0;
	if (c->P->tab.dev[ix].flags & TBP_F_NOPS) {
		*on = 1;
		return 0;
	}
	if ((c->rmask >> ix) & 1u) {
		v = c->rv[ix];
	} else {
		if (!in_time(c, c->P->tab.dev[ix].ps))
			return -1;
		v = rd(c, c->P->tab.dev[ix].ps);
	}
	tbe_note(&c->P->eng, (unsigned)ix, v);
	*b = v & 0xffu;
	*on = *b == 0xffu;
	return 0;
}

/* the first call of a port: every was-on word must still read on (UEFI may have changed one between init and Windows). Out of
 * budget: E_BUSY, the re-check stays owed and the next call goes on from the first word not read yet (recheck_next), so two slow
 * words never need to fit in one call. */
static int recheck(struct call *c)
{
	struct tbsvc_pwr_port *P = c->P;
	unsigned i;

	for (i = P->recheck_next; i < P->tab.ndev; i++) {
		const struct tbp_dev *d = &P->tab.dev[i];
		uint32_t v;

		P->recheck_next = (uint8_t)i;
		if (!(d->flags & TBP_F_WASON) || (d->flags & TBP_F_NOPS))
			continue;
		if (!in_time(c, d->ps))
			return TBSVC_E_BUSY;
		v = rd(c, d->ps);
		c->rv[i] = v;
		c->rmask |= 1u << i;
		if ((v & 0xffu) != 0xffu) {
			P->rechecked = 1;
			P->avail = 0;
			return TBSVC_E_HW;
		}
	}
	P->rechecked = 1;
	return TBSVC_OK;
}

/* COMMON and PHYMXWRAP: 1 on, 0 off, -1 out of budget */
static int phy_check(struct call *c)
{
	uint32_t b;
	int on0, on1;

	if (gate(c, c->P->tab.phy[TBP_PHY_COMMON], &b, &on0) || gate(c, c->P->tab.phy[TBP_PHY_MXWRAP], &b, &on1))
		return -1;
	c->P->phy_on = (uint8_t)(on0 && on1);
	return c->P->phy_on;
}

static int eng_status(int r)
{
	return r == TBE_OK ? TBSVC_OK : r == TBE_PENDING ? TBSVC_PENDING : r == TBE_E_HW ? TBSVC_E_HW : TBSVC_E_TIMEOUT;
}

static int run_engine(struct call *c, uint32_t spin_us)
{
	struct tbsvc_pwr_port *P = c->P;
	int r = tbe_run(&P->eng, &c->hw->io, c->deadline, spin_us, 0);

	if (tbe_all_acio_off(&P->eng)) { /* the epoch ends only when every ACIO word reads ACTUAL 0 */
		P->edge_written = 0;
		P->edge_done = 0;
	}
	return eng_status(r);
}

/* QUERY's x3. The two PHY slots are read (and set phy_on, no second read of them). The other slots (the four ACIO words, the first
 * other closure device) are not read: their byte is the engine's last read of the word (EL2 is their only writer and reads them on
 * every ACIO / SETTLE / RELEASE_PORT call; a was-on word: its init word, or the launch re-check's read in this call). P2a follow-up:
 * QUERY was 7 PS reads + the LSTX pin, 15 us; with the launch re-check it overran the budget (24.8 us, E_BUSY at the first call).
 * 0, or E_BUSY when the budget is gone. */
static int summary(struct call *c, uint64_t *out)
{
	const struct tbp_port *t = &c->P->tab;
	int slot[8], on[2] = {0, 0};
	uint64_t s = 0;
	unsigned k, i;

	slot[0] = t->phy[TBP_PHY_COMMON];
	slot[1] = t->phy[TBP_PHY_MXWRAP];
	for (k = 0; k < 4; k++)
		slot[2 + k] = t->acio[k];
	slot[6] = -1;
	slot[7] = -1;
	for (i = 0; i < t->ndev && slot[6] < 0; i++)
		if (!(t->dev[i].flags & (TBP_F_PHY | TBP_F_ACIO | TBP_F_NOPS)) && tbp_in_acio_closure(t, i))
			slot[6] = (int)i;
	for (k = 0; k < 8; k++) {
		uint32_t b = 0xffu;

		if (k < 2) {
			if (gate(c, slot[k], &b, &on[k]))
				return TBSVC_E_BUSY;
		} else if (slot[k] >= 0 && !(t->dev[slot[k]].flags & TBP_F_NOPS)) {
			b = (((c->rmask >> slot[k]) & 1u) ? c->rv[slot[k]] : c->P->eng.d[slot[k]].last) & 0xffu;
		}
		s |= (uint64_t)b << (8 * k);
	}
	c->P->phy_on = (uint8_t)(on[0] && on[1]);
	*out = s;
	return TBSVC_OK;
}

/* an OFF request answers OK only when every ACIO word is at ACTUAL 0 in the engine's view */
static int off_result(const struct call *c, int st)
{
	return st == TBSVC_OK && !tbe_all_acio_off(&c->P->eng) ? TBSVC_E_HW : st;
}

static int edge_bits(const struct tbsvc_pwr *pw, unsigned port, uint32_t *w, uint32_t *busy)
{
	if (port == 2) {
		*w = RCFG_EDGE_P2;
		*busy = RCFG_BUSY_P2;
		return 0;
	}
	if (port == 3 && pw->edge_port3) {
		*w = RCFG_EDGE_P3;
		*busy = RCFG_BUSY_P3;
		return 0;
	}
	return -1;
}

static int op_edge(struct call *c)
{
	struct tbsvc_pwr_port *P = c->P;
	uint32_t w, busy, v;

	if (edge_bits(c->pw, c->port, &w, &busy))
		return TBSVC_E_NOSYS;
	if (tbe_acio_state(&P->eng) != 2 || P->edge_written)
		return TBSVC_E_PRECOND;
	if (!in_time(c, c->pw->reconfig_pa))
		return TBSVC_E_BUSY;
	v = rd(c, c->pw->reconfig_pa);
	c->raw[0] = v;
	if (v & busy)
		return TBSVC_E_BUSY;
	if (!in_time(c, c->pw->reconfig_pa))
		return TBSVC_E_BUSY;
	wr(c, c->pw->reconfig_pa, w);
	P->edge_t = now(c);
	P->edge_written = 1;
	P->edge_raw[0] = v;
	P->edge_raw[1] = 0;
	P->edge_raw[2] = 0;
	P->edge_reads = 0;
	return TBSVC_PENDING; /* no spin: the busy bit clears after ~590 us (P0), EDGE_STATUS sees it */
}

static int op_edge_status(struct call *c)
{
	struct tbsvc_pwr_port *P = c->P;
	uint32_t w, busy, v;

	if (edge_bits(c->pw, c->port, &w, &busy))
		return TBSVC_E_NOSYS;
	if (!P->edge_written)
		return TBSVC_E_PRECOND;
	if (P->edge_done)
		return TBSVC_OK;
	if (!in_time(c, c->pw->reconfig_pa))
		return TBSVC_PENDING;
	v = rd(c, c->pw->reconfig_pa);
	c->raw[2] = v;
	if (!P->edge_reads++)
		P->edge_raw[1] = v; /* the first read after the write */
	if (!(v & busy)) {
		P->edge_raw[2] = v;
		P->edge_ticks = (uint32_t)(now(c) - P->edge_t);
		P->edge_done = 1;
		return TBSVC_OK;
	}
	if (now(c) - P->edge_t > (uint64_t)TBPWR_EDGE_CEIL_US * c->hw->io.tpu)
		return TBSVC_E_TIMEOUT;
	return TBSVC_PENDING;
}

static int lstx_set(struct call *c, unsigned want)
{
	struct tbsvc_pwr_port *P = c->P;
	uint64_t pa = P->tab.lstx_pa;
	uint32_t v, nv;

	/* FUNC1 needs the edge done and ACIO ON with the ON request standing: not while ACIO falls (an OFF or RELEASE_PORT that is still
	 * PENDING keeps the epoch, so edge_done alone is not enough) */
	if (want == TBPWR_LSTX_FUNC1 && (!P->edge_done || !P->eng.acio_on || tbe_acio_state(&P->eng) != 2))
		return TBSVC_E_PRECOND;
	if (want != TBPWR_LSTX_FUNC1 && P->lstx != TBPWR_LSTX_FUNC1)
		return TBSVC_E_PRECOND;
	if (!pa)
		return TBSVC_E_HW;
	if (!in_time(c, pa))
		return TBSVC_E_BUSY;
	v = rd(c, pa);
	c->raw[0] = v;
	if (v & TBPWR_LSTX_LOCK)
		return TBSVC_E_HW;
	if (want == TBPWR_LSTX_FUNC1) {
		if (P->lstx == TBPWR_LSTX_FUNC1 && (v & TBPWR_LSTX_FUNC_MASK) == TBPWR_LSTX_FUNC1_BITS)
			return TBSVC_OK;
		nv = (v & ~TBPWR_LSTX_FUNC_MASK) | TBPWR_LSTX_FUNC1_BITS;
	} else {
		if ((v & TBPWR_LSTX_FUNC_MASK) != TBPWR_LSTX_FUNC1_BITS) /* the readback carries the pin level in bit 0: compare the function bits */
			return TBSVC_E_HW;
		nv = (v & ~TBPWR_LSTX_HOLD_MASK) | (want == TBPWR_LSTX_HOLD_HIGH ? TBPWR_LSTX_HOLD_HIGH_BITS : TBPWR_LSTX_HOLD_LOW_BITS);
	}
	if (!in_time(c, pa))
		return TBSVC_E_BUSY;
	wr(c, pa, nv);
	c->raw[1] = nv;
	P->lstx = (uint8_t)want;
	return TBSVC_OK;
}

static int do_op(struct call *c, uint64_t op, uint64_t arg, struct tbsvc_res *res)
{
	struct tbsvc_pwr_port *P = c->P;
	int st;

	if (op >= TBPWR_NOPS)
		return TBSVC_E_INVAL;
	switch (op) {
	case TBPWR_OP_QUERY:
		if (arg != 0)
			return TBSVC_E_INVAL;
		res->r[1] = ((uint64_t)TBPWR_ABI_MAJOR << 48) | ((uint64_t)TBPWR_ABI_MINOR << 32) | TBPWR_CAP_ACIO | TBPWR_CAP_EDGE_P2 |
			    (c->pw->edge_port3 ? TBPWR_CAP_EDGE_P3 : 0) | TBPWR_CAP_LSTX | TBPWR_CAP_RELEASE;
		res->r[2] = 0xffffffffffffffffull;
		if (!P->avail) /* a refused table may be partial (a PS read faulted, no device list): nothing of it is read */
			return TBSVC_OK;
		{
			uint64_t sm;

			st = summary(c, &sm);
			if (st != TBSVC_OK)
				return st;
			res->r[2] = sm;
		}
		return TBSVC_OK; /* the LSTX pin is not read: x1 carries EL2's own LSTX state; the LSTX ops trace the pin word */
	case TBPWR_OP_ACIO:
		if (arg > 1)
			return TBSVC_E_INVAL;
		if (!P->avail)
			return TBSVC_E_HW;
		if (arg == 1) {
			st = phy_check(c);
			if (st < 0)
				return TBSVC_E_BUSY;
			if (!st)
				return TBSVC_E_PRECOND;
		}
		if (arg == 0 && P->lstx == TBPWR_LSTX_FUNC1)
			return TBSVC_E_PRECOND;
		tbe_request(&P->eng, (int)arg);
		/* spin only on OFF: an ON's first writes are the roots (ATC1_CIO 10-13 us, P0), nothing under them can settle in 5 us */
		st = run_engine(c, arg ? 0 : TBPWR_SPIN_US);
		return arg ? st : off_result(c, st);
	case TBPWR_OP_EDGE:
		if (arg != 0)
			return TBSVC_E_INVAL;
		if (!P->avail)
			return TBSVC_E_HW;
		return op_edge(c);
	case TBPWR_OP_EDGE_STATUS:
		if (arg != 0)
			return TBSVC_E_INVAL;
		if (!P->avail)
			return TBSVC_E_HW;
		return op_edge_status(c);
	case TBPWR_OP_LSTX:
		if (arg < 1 || arg > 3)
			return TBSVC_E_INVAL;
		if (!P->avail)
			return TBSVC_E_HW;
		return lstx_set(c, (unsigned)arg);
	case TBPWR_OP_SETTLE:
		if (arg != 0)
			return TBSVC_E_INVAL;
		if (!P->avail)
			return TBSVC_E_HW;
		return run_engine(c, 0);
	case TBPWR_OP_RELEASE_PORT:
		if (arg != 2 && arg != 3)
			return TBSVC_E_INVAL;
		if (!P->avail)
			return TBSVC_E_HW;
		if (P->lstx == TBPWR_LSTX_FUNC1) {
			st = lstx_set(c, (unsigned)arg);
			if (st != TBSVC_OK)
				return st;
		}
		tbe_request(&P->eng, 0);
		return off_result(c, run_engine(c, 0)); /* no spin (P2a follow-up review): PENDING, the driver calls SETTLE */
	default:
		return TBSVC_E_INVAL;
	}
}

static void trace(struct tbsvc_pwr *pw, const struct call *c, uint8_t op, uint64_t arg, int st, uint32_t ticks, uint32_t state, uint32_t writes)
{
	struct tbsvc_pwr_trace *tr = &pw->ring[pw->ring_n % TBPWR_NTRACE];

	tr->op = op;
	tr->port = (uint8_t)c->port;
	tr->arg = (uint8_t)(arg < 0xff ? arg : 0xff);
	tr->st = (int8_t)st;
	tr->ticks = ticks;
	tr->t0 = c->t0;
	tr->raw[0] = c->raw[0];
	tr->raw[1] = c->raw[1];
	tr->raw[2] = c->raw[2];
	tr->state = (uint16_t)state;
	tr->writes = (uint16_t)writes;
	pw->ring_n++;
}

int tbsvc_pwr_handler(struct tbsvc *s, void *hctx, const struct tbsvc_req *req, struct tbsvc_res *res)
{
	struct tbsvc_pwr *pw = hctx;
	struct call c;
	uint32_t w0;
	uint64_t op, arg;
	int st;

	if (!pw || !pw->hw || req->port < 2 || req->port > 3) /* the dispatcher refused every other port already */
		return TBSVC_E_INVAL;
	if (!pw->hw->trylock(pw->hw->io.ctx)) {
		__atomic_fetch_add(&pw->busy, 1, __ATOMIC_RELAXED);
		return TBSVC_E_BUSY;
	}
	__atomic_store_n(&pw->seq, pw->seq + 1, __ATOMIC_RELAXED); /* odd: changing */
	__atomic_thread_fence(__ATOMIC_RELEASE);
	c.pw = pw;
	c.hw = pw->hw;
	c.port = req->port;
	c.P = &pw->p[req->port - 2];
	/* an OFF / RELEASE closes the port's forwarded-interrupt gate before its first write, and outside the call's time budget (the AIC mask writes
	 * of up to 30 rows must not eat the budget of the PS writes: a budget refusal answers E_BUSY, and a retry would close the gate again) */
	if (pw->hw->irq_gate && ((req->a[1] == TBPWR_OP_ACIO && req->a[2] == 0) || req->a[1] == TBPWR_OP_RELEASE_PORT))
		pw->hw->irq_gate(pw->hw->io.ctx, c.port, 0);
	c.t0 = now(&c);
	c.deadline = c.t0 + (uint64_t)TBPWR_CALL_BUDGET_US * c.hw->io.tpu;
	c.raw[0] = c.raw[1] = c.raw[2] = 0;
	c.rmask = 0;
	c.nrd = c.rd_max = 0;
	c.rd_max_pa = 0;
	op = req->a[1];
	arg = req->a[2];
	w0 = c.P->eng.writes;
	st = TBSVC_OK;
	if (c.P->avail && !c.P->rechecked)
		st = recheck(&c);
	/* the root complex of this port has its gate on (TB_RC): ACIO off and RELEASE_PORT would lower the closure under it (no implicit cascade, obtb runs TB_RC off first) */
	if (st == TBSVC_OK && s && ((op == TBPWR_OP_ACIO && arg == 0) || op == TBPWR_OP_RELEASE_PORT) && (s->state[c.port] & TBSVC_PRE_RC_UP))
		st = TBSVC_E_PRECOND;
	else if (st == TBSVC_OK)
		st = do_op(&c, op, arg, res);
	else if (st == TBSVC_E_HW && op == TBPWR_OP_QUERY && arg == 0) /* QUERY still answers, with the port marked unavailable */
		st = do_op(&c, op, arg, res);
	c.P->calls++;
	pw->calls++;
	if (st < 0)
		c.P->last_err = (uint8_t)(-st);
	if (op == TBPWR_OP_QUERY) { /* QUERY's trace entry: reads (re-check included), the slowest one in ticks, its address (low 32 bits) */
		c.raw[0] = c.nrd;
		c.raw[1] = c.rd_max;
		c.raw[2] = (uint32_t)c.rd_max_pa;
	}
	res->r[0] = tbsvc_pwr_state(pw, c.port);
	{
		uint32_t ticks = (uint32_t)(now(&c) - c.t0);

		if (op != TBPWR_OP_QUERY)
			res->r[1] = ticks;
		if (op < TBPWR_NOPS && ticks > pw->max_ticks[op])
			pw->max_ticks[op] = ticks;
		trace(pw, &c, (uint8_t)(op < 0xfd ? op : 0xfd), arg, st, ticks, (uint32_t)res->r[0], c.P->eng.writes - w0);
	}
	if (pw->hw->irq_gate) /* the rows follow the ACIO state the call leaves: unmaskable only while it is fully on and still requested on (an OFF in progress keeps it shut) */
		pw->hw->irq_gate(pw->hw->io.ctx, c.port, c.P->avail && c.P->eng.acio_on && tbe_acio_state(&c.P->eng) == 2);
	if (s) { /* mirrored for the record only: the allow table is not enforced */
		int a = c.P->avail ? tbe_acio_state(&c.P->eng) : 0;

		tbsvc_state_set(s, c.port, (uint16_t)((a == 2 ? TBSVC_PRE_CIO_PS : 0) | (c.P->phy_on ? TBSVC_PRE_ATC_PS : 0)),
				(uint16_t)((a == 2 ? 0 : TBSVC_PRE_CIO_PS) | (c.P->phy_on ? 0 : TBSVC_PRE_ATC_PS)));
	}
	__atomic_thread_fence(__ATOMIC_RELEASE);
	__atomic_store_n(&pw->seq, pw->seq + 1, __ATOMIC_RELAXED); /* even: stable */
	pw->hw->unlock(pw->hw->io.ctx);
	return st;
}

int tbsvc_pwr_park_all(struct tbsvc_pwr *pw, uint32_t wait_us)
{
	int left = 0;
	unsigned i;

	if (!pw || !pw->hw || !pw->hw->trylock(pw->hw->io.ctx))
		return -1;
	__atomic_store_n(&pw->seq, pw->seq + 1, __ATOMIC_RELAXED); /* odd: changing */
	__atomic_thread_fence(__ATOMIC_RELEASE);
	if (pw->hw->irq_gate)
		for (i = 0; i < 2; i++)
			pw->hw->irq_gate(pw->hw->io.ctx, i + 2, 0);
	for (i = 0; i < 2; i++) {
		struct tbsvc_pwr_port *P = &pw->p[i];
		struct call c;
		uint64_t end;
		uint32_t w0 = P->eng.writes;
		int r = TBE_PENDING;

		if (!P->avail)
			continue;
		if (!P->eng.writes && P->lstx == TBPWR_LSTX_UNTOUCHED && !P->edge_written)
			continue; /* never used in this boot: nothing of EL2's to undo, no write */
		c.pw = pw;
		c.hw = pw->hw;
		c.port = i + 2;
		c.P = P;
		c.t0 = now(&c);
		end = c.t0 + (uint64_t)wait_us * c.hw->io.tpu;
		c.deadline = end;
		c.raw[0] = c.raw[1] = c.raw[2] = 0;
		c.rmask = 0;
		c.nrd = c.rd_max = 0;
		c.rd_max_pa = 0;
		if (P->lstx == TBPWR_LSTX_FUNC1) /* INFERRED: the macOS no-cable branch holds the line low */
			(void)lstx_set(&c, TBPWR_LSTX_HOLD_LOW);
		if (P->lstx == TBPWR_LSTX_FUNC1) { /* the hold failed: ACIO stays as it is (off under FUNC1 is refused) */
			left |= 1 << i;
		} else {
			tbe_request(&P->eng, 0);
			while (now(&c) < end && (r == TBE_PENDING || r == TBE_OK) && tbe_pending(&P->eng))
				r = tbe_run(&P->eng, &c.hw->io, end, wait_us, 0);
			if (tbe_all_acio_off(&P->eng)) {
				P->edge_written = 0;
				P->edge_done = 0;
			} else {
				left |= 1 << i;
			}
		}
		c.raw[0] = (uint32_t)tbe_acio_state(&P->eng); /* park entry: raw = acio state, lstx, last engine result */
		c.raw[1] = P->lstx;
		c.raw[2] = (uint32_t)r;
		trace(pw, &c, TBPWR_TRACE_PARK, 0, (left >> i) & 1 ? TBSVC_E_HW : TBSVC_OK, (uint32_t)(now(&c) - c.t0), tbsvc_pwr_state(pw, c.port),
		      P->eng.writes - w0);
	}
	__atomic_thread_fence(__ATOMIC_RELEASE);
	__atomic_store_n(&pw->seq, pw->seq + 1, __ATOMIC_RELAXED); /* even: stable */
	pw->hw->unlock(pw->hw->io.ctx);
	return left;
}

int tbsvc_pwr_snapshot(const struct tbsvc_pwr *pw, struct tbsvc_pwr *out)
{
	unsigned tries, i;

	for (tries = 0; tries < 16; tries++) {
		uint32_t s1 = __atomic_load_n(&pw->seq, __ATOMIC_ACQUIRE), s2;
		const volatile unsigned char *src = (const volatile unsigned char *)pw;
		unsigned char *dst = (unsigned char *)out;

		if (s1 & 1u)
			continue;
		for (i = 0; i < sizeof *pw; i++)
			dst[i] = src[i];
		__atomic_thread_fence(__ATOMIC_ACQUIRE);
		s2 = __atomic_load_n(&pw->seq, __ATOMIC_RELAXED);
		if (s1 == s2) {
			unsigned k, h;

			for (i = 0; i < 2; i++) { /* the engine points into the copied table and the copied share */
				out->p[i].eng.t = &out->p[i].tab;
				if (out->p[i].eng.sh)
					out->p[i].eng.sh = &out->share;
			}
			for (k = 0; k < TBE_NSHARE; k++)
				for (h = 0; h < TBE_NHOLD; h++)
					for (i = 0; i < 2; i++)
						if (out->share.s[k].h[h] == &pw->p[i].eng)
							out->share.s[k].h[h] = &out->p[i].eng;
			return 0;
		}
	}
	return -1;
}
