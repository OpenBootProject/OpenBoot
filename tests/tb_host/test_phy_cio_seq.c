/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
// TB_SOURCES: tb_phy_cio_seq.c
/* Host test of phy_cio_seq.c with a fake MMIO. The golden traces below are written by hand from
 * the observed bring-up (up) and teardown (down) sequence with the fake's initial register values; they are not
 * produced by the code under test. */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "tb_phy_cio_seq.h"

/* atc-phy1 row PAs */
#define R2   0x2ab000000ull
#define R5   0x2ab000a00ull
#define R8   0x2ab003200ull
#define R38  0x2ab140000ull
#define R39  0x2ab200000ull
#define R41  0x2a8000000ull
#define R43  0x2ab250000ull

enum { E_R, E_W, E_D, E_P, E_H };
struct ev { int k; uint64_t a; uint32_t v, m, w; };

#define MAXEV 512
#define MAXREG 128
struct fake {
	struct ev ev[MAXEV]; int nev;
	uint64_t ra[MAXREG]; uint32_t rv[MAXREG]; int nr;
	int powerup_done;     /* set by a write of R39+0 with bit3 */
	int viol;             /* access to row 2 / 38 before powerup_done */
	int fw;               /* R38+0x40 bit0 written */
	int fail_ack_hi;      /* injection: AHB ack never goes high */
	int fail_uc;          /* injection: UC_TNBL_DONE never set */
	int force_stat;       /* >= 0: R39+4 reads this value */
	int hook_mxon, hook_mxoff, hook_mbi, hook_down, hook_parta;
};

static int is_row2_38(uint64_t a) { return (a >= R2 && a < R2 + 0x4000) || (a >= R38 && a < R38 + 0x1c000); }
static void rec(struct fake *f, int k, uint64_t a, uint32_t v, uint32_t m, uint32_t w)
{
	if (f->nev < MAXEV) { struct ev e = { k, a, v, m, w }; f->ev[f->nev++] = e; }
}
static uint32_t *slot(struct fake *f, uint64_t a)
{
	int i;
	for (i = 0; i < f->nr; i++) if (f->ra[i] == a) return &f->rv[i];
	f->ra[f->nr] = a; f->rv[f->nr] = 0;
	return &f->rv[f->nr++];
}
static void setr(struct fake *f, uint64_t a, uint32_t v) { *slot(f, a) = v; }
static uint32_t getr(struct fake *f, uint64_t a)
{
	if (a == R39 + 4 && f->force_stat >= 0) return (uint32_t)f->force_stat;
	if (a == R39 + 4) /* status follows the control bits 0,1 and the AHB request (ack = req) */
		return (*slot(f, R39) & 3u) | ((*slot(f, R39 + 0x2c) & 1u) && !f->fail_ack_hi ? 0x100u : 0);
	if (a == R2 + 0x260) return f->fw && !f->fail_uc ? 0x400u : 0;
	return *slot(f, a);
}
static uint32_t f_read(void *c, uint64_t a)
{
	struct fake *f = c;
	if (is_row2_38(a) && !f->powerup_done) f->viol++;
	rec(f, E_R, a, 0, 0, 0);
	return getr(f, a);
}
static void f_write(void *c, uint64_t a, uint32_t v)
{
	struct fake *f = c;
	if (is_row2_38(a) && !f->powerup_done) f->viol++;
	rec(f, E_W, a, v, 0, 0);
	if (a == R39 && (v & 8)) f->powerup_done = 1;
	if (a == R38 + 0x40 && (v & 1)) f->fw = 1;
	setr(f, a, v);
}
static int f_poll(void *c, uint64_t a, uint32_t m, uint32_t w, uint32_t t)
{
	struct fake *f = c;
	if (is_row2_38(a) && !f->powerup_done) f->viol++;
	rec(f, E_P, a, t, m, w);
	return (getr(f, a) & m) == w ? TB_OK : TB_ERR_TIMEOUT;
}
static void f_delay(void *c, uint32_t us) { rec(c, E_D, 0, us, 0, 0); }
static void *f_alloc(void *c, size_t n) { (void)c; return malloc(n); }
static void f_free(void *c, void *p) { (void)c; free(p); }
static int h_mxon(void *c, int on)
{
	struct fake *f = c;
	rec(f, E_H, on, 0, 0, 0);
	if (on) f->hook_mxon++; else f->hook_mxoff++;
	return 0;
}
static int h_mbi(void *c) { ((struct fake *)c)->hook_mbi++; rec(c, E_H, 10, 0, 0, 0); return 0; }
static void h_down(void *c) { ((struct fake *)c)->hook_down++; rec(c, E_H, 11, 0, 0, 0); }
static int h_parta(void *c)
{
	struct fake *f = c;
	f->hook_parta++;
	rec(f, E_H, 12, 0, 0, 0);
	if (!f->powerup_done) f->viol++;
	return 0;
}

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)

/* hand-made tunable records: {w0, mask, value}; class 4 = (4u << 27) */
static const uint32_t t_axi[]  = { (4u<<27)|0x20, 0xff, 0x12,            /* 0 -> 0x12: written */
				   (31u<<27)|0x10, 0xff, 0xff,           /* class 31: skipped */
				   (4u<<27)|0x24, 0xf, 0x0 };            /* no change: not written */
static const uint32_t t_com[]  = { (4u<<27)|0x08, 0x1, 0x1 };            /* ATC_COMMON_CFG +0x08 */
static const uint32_t t_aus[]  = { (4u<<27)|0x04, 0x7c, 0x54 };          /* AUS40CMN_SHM */
static const uint32_t t_pll[]  = { (4u<<27)|0x30, 0x1f, 0xf };           /* AUSPLL_CORE +0x30 */

static void mkcfg(struct fake *f, struct tb_ops *ops, struct tb_phy_cio_cfg *c)
{
	static const unsigned rows[] = { 2, 3, 5, 8, 9, 10, 16, 18, 20, 25, 27, 29, 38, 39, 40, 41, 42, 43 };
	static const uint64_t pas[] = { R2, 0x2ab000400ull, R5, R8, 0x2ab003800ull, 0x2ab003a00ull, 0x2ab009000ull, 0x2ab00b000ull,
		0x2ab00d000ull, 0x2ab019000ull, 0x2ab01b000ull, 0x2ab01d000ull, R38, R39, 0x2ab244000ull, R41, 0x2a8020000ull, R43 };
	size_t i;
	memset(f, 0, sizeof *f);
	f->force_stat = -1;
	memset(c, 0, sizeof *c);
	ops->ctx = f; ops->read32 = f_read; ops->write32 = f_write; ops->poll32 = f_poll; ops->delay_us = f_delay;
	ops->alloc = f_alloc; ops->free = f_free; ops->log = NULL;
	c->ops = ops;
	c->phy_index = 1;
	for (i = 0; i < sizeof rows / sizeof *rows; i++) { c->row_pa[rows[i]] = pas[i]; c->row_len[rows[i]] = 0x4000; }
	c->row_len[41] = 0x8000;
	c->tun[TB_TUN_AXI2AF].rec = t_axi;        c->tun[TB_TUN_AXI2AF].n = 3;
	c->tun[TB_TUN_ATC_COMMON_CFG].rec = t_com; c->tun[TB_TUN_ATC_COMMON_CFG].n = 1;
	c->tun[TB_TUN_AUS40CMN_SHM].rec = t_aus;  c->tun[TB_TUN_AUS40CMN_SHM].n = 1;
	c->tun[TB_TUN_AUSPLL_CORE].rec = t_pll;   c->tun[TB_TUN_AUSPLL_CORE].n = 1;
	c->hooks.ctx = f; c->hooks.mxwrap_power = h_mxon; c->hooks.mbi_ready = h_mbi;
	c->hooks.mbi_power_down = h_down; c->hooks.shutdown_parta = h_parta;
	/* initial register state: PHY off (clamp asserted), AHB request left set, row 2 words all ones where cleared */
	setr(f, R39, 0x4); setr(f, R39 + 0x2c, 1);
	setr(f, R2 + 0x6c, 0xffffffffu); setr(f, R2 + 0x78, 0xffffffffu); setr(f, R2 + 0x120, 0xffffffffu);
}

/* golden: sequence of non-read events for tb_phy_cio_up(flip = 1) from mkcfg's initial state.
 * Derived by hand from (A1..D7). */
#define W(a, v) { E_W, a, v, 0, 0 }
#define D(us)   { E_D, 0, us, 0, 0 }
#define P(a, m, w, t) { E_P, a, t, m, w }
#define H(n)    { E_H, n, 0, 0, 0 }
static const struct ev golden_up[] = {
	W(R39 + 0, 0x5), D(1), P(R39 + 4, 0x1, 0x1, 1000),          /* A1 + poll <= 1 ms */
	D(1),                                                        /* A2 */
	W(R39 + 0, 0x7), D(1), P(R39 + 4, 0x2, 0x2, 1000),          /* A3 */
	D(1),                                                        /* A4 */
	W(R39 + 0, 0x3), D(1),                                       /* A5 clamp off */
	H(1),                                                        /* A6 PHYMXWRAP on */
	W(R39 + 0x2c, 0x0), P(R39 + 4, 0x100, 0x0, 1000),           /* A7 */
	D(1), W(R39 + 0, 0xb),                                       /* A8 */
	W(R41 + 0x20, 0x12), W(R43 + 0x08, 0x1),                     /* B1 (only changed words) */
	W(R5 + 0x04, 0x54), W(R8 + 0x30, 0xf),                       /* B2 */
	W(R2 + 0x6c, 0xffffff03u), W(R2 + 0x78, 0xffffffe1u), W(R2 + 0x6c, 0xffffff02u), /* B4 B5 B6 */
	W(R2 + 0x0c, 0x0), D(1),                                     /* C1 */
	W(R2 + 0x10, 0x10), D(1), W(R2 + 0x10, 0x50), D(1), W(R2 + 0x10, 0x51), D(1), W(R2 + 0x10, 0x55), D(1), /* C2 lane 0 */
	W(R2 + 0x0c, 0x400), D(1), W(R2 + 0x0c, 0x1400), D(1), W(R2 + 0x0c, 0x1440), D(1), W(R2 + 0x0c, 0x1540), D(1),
	W(R2 + 0x0c, 0x1540), D(1), W(R2 + 0x0c, 0x11540), D(1),
	W(R2 + 0x120, 0xffffffbfu), D(1), W(R2 + 0x120, 0xffffffbbu), D(1), W(R2 + 0x120, 0xfffffbbbu), D(1), /* C3 lane 0 */
	W(R2 + 0x10, 0x75), D(1), W(R2 + 0x10, 0xf5), D(1), W(R2 + 0x10, 0xf7), D(1), W(R2 + 0x10, 0xff), D(1), /* C4 lane 1 */
	W(R2 + 0x0c, 0x11d40), D(1), W(R2 + 0x0c, 0x13d40), D(1), W(R2 + 0x0c, 0x13dc0), D(1), W(R2 + 0x0c, 0x13fc0), D(1),
	W(R2 + 0x0c, 0x13fc0), D(1), W(R2 + 0x0c, 0x33fc0), D(1),
	W(R2 + 0x120, 0xfffffb3bu), D(1), W(R2 + 0x120, 0xfffffb33u), D(1), W(R2 + 0x120, 0xfffff333u), D(1),
	D(10), D(10),                                                /* D1 */
	W(R38 + 0x40, 0x1), D(10),                                   /* D2 */
	H(10),                                                       /* D4 MBI endpoint */
	D(5000),                                                     /* D5 */
	P(R2 + 0x260, 0x400, 0x400, 1000000),                        /* D6 UC_TNBL_DONE <= 1 s */
	W(R39 + 0, 0x1b), D(100)                                     /* D7 */
};
#define NGUP (sizeof golden_up / sizeof golden_up[0])

/* golden for tb_phy_cio_down_partb from state R39+0 = 0x1b, R39+8 = 1 */
#define R39s(o) (R39 + (o))
static const struct ev golden_downb[] = {
	H(0),
	W(R39 + 0x2c, 0x1), P(R39 + 4, 0x100, 0x100, 1000),         /* AHB clock first */
	W(R39 + 0, 0x0b), D(1),                                      /* PHY reset */
	W(R39 + 0, 0x03), D(1),                                      /* AHB reset */
	W(R39 + 0, 0x07), D(1),                                      /* clamp */
	W(R39 + 0, 0x05), D(1),                                      /* sleep big */
	W(R39 + 0, 0x04), D(1),                                      /* sleep small */
	W(R39 + 8, 0x0), D(1)                                        /* spare bit 0 */
};
#define NGDB (sizeof golden_downb / sizeof golden_downb[0])

/* compare the non-read events with a golden list */
static int match(const struct fake *f, const struct ev *g, size_t n, size_t from_ev)
{
	size_t i, j = 0;
	for (i = from_ev; i < (size_t)f->nev; i++) {
		const struct ev *e = &f->ev[i];
		if (e->k == E_R) continue;
		if (j >= n) { printf("  extra event %zu kind %d a=%llx v=%x\n", i, e->k, (unsigned long long)e->a, e->v); return 0; }
		if (e->k != g[j].k || e->a != g[j].a || e->v != g[j].v || e->m != g[j].m || e->w != g[j].w) {
			printf("  mismatch at golden %zu: got k=%d a=%llx v=%x m=%x w=%x, want k=%d a=%llx v=%x m=%x w=%x\n", j,
			       e->k, (unsigned long long)e->a, e->v, e->m, e->w, g[j].k, (unsigned long long)g[j].a, g[j].v, g[j].m, g[j].w);
			return 0;
		}
		j++;
	}
	if (j != n) { printf("  short: %zu of %zu golden events\n", j, n); return 0; }
	return 1;
}

static int first_idx(const struct fake *f, uint64_t lo, uint64_t hi)
{
	int i;
	for (i = 0; i < f->nev; i++)
		if ((f->ev[i].k == E_R || f->ev[i].k == E_W || f->ev[i].k == E_P) && f->ev[i].a >= lo && f->ev[i].a < hi) return i;
	return -1;
}

int main(void)
{
	struct fake f; struct tb_ops ops; struct tb_phy_cio_cfg c; struct tb_phy_cio p;
	int i, r;

	/* 1. full up: golden order, values, delays, poll order and timeouts */
	mkcfg(&f, &ops, &c);
	CHECK(tb_phy_cio_init(&p, &c) == TB_OK);
	r = tb_phy_cio_up(&p, 1);
	CHECK(r == TB_OK);
	CHECK(match(&f, golden_up, NGUP, 0));

	/* 2. row 2 / 38: no access before powerup_rst (A8 write of R39+0 bit3), by the fake and by event order */
	CHECK(f.viol == 0);
	{
		int a8 = -1, r2 = first_idx(&f, R2, R2 + 0x4000), r38 = first_idx(&f, R38, R38 + 0x1c000);
		for (i = 0; i < f.nev; i++)
			if (f.ev[i].k == E_W && f.ev[i].a == R39 && (f.ev[i].v & 8)) { a8 = i; break; }
		CHECK(a8 >= 0 && r2 > a8 && r38 > a8);
	}
	CHECK(f.hook_mxon == 1 && f.hook_mbi == 1);

	/* 2b. split form: powerup_rst, then tb_phy_cio_up_after_rst gives the same golden events; after_rst alone is refused
	 * before powerup_rst (no row 2 / 38 access) */
	mkcfg(&f, &ops, &c);
	CHECK(tb_phy_cio_init(&p, &c) == TB_OK);
	CHECK(tb_phy_cio_up_after_rst(&p, 1) != TB_OK && f.viol == 0);
	CHECK(first_idx(&f, R2, R2 + 0x4000) < 0 && first_idx(&f, R38, R38 + 0x1c000) < 0);
	mkcfg(&f, &ops, &c);
	CHECK(tb_phy_cio_init(&p, &c) == TB_OK);
	CHECK(tb_phy_cio_powerup_rst(&p) == TB_OK);
	CHECK(tb_phy_cio_up_after_rst(&p, 1) == TB_OK);
	CHECK(match(&f, golden_up, NGUP, 0) && f.viol == 0 && p.fw_started == 1);

	/* 3. a UC_TNBL_DONE timeout surfaces as an error at D6 (row 2 / 38 still never touched early) */
	mkcfg(&f, &ops, &c);
	CHECK(tb_phy_cio_init(&p, &c) == TB_OK);
	f.fail_uc = 1;
	r = tb_phy_cio_up(&p, 0);
	CHECK(r == TB_ERR_TIMEOUT && p.fail_step && strcmp(p.fail_step, "D6") == 0);
	CHECK(f.viol == 0);

	/* 3b. an A1 ack timeout stops the sequence before any row 2 / 38 access */
	mkcfg(&f, &ops, &c);
	CHECK(tb_phy_cio_init(&p, &c) == TB_OK);
	f.force_stat = 0;
	r = tb_phy_cio_up(&p, 0);
	CHECK(r == TB_ERR_TIMEOUT && p.fail_step && strcmp(p.fail_step, "A1p") == 0);
	CHECK(first_idx(&f, R2, R2 + 0x4000) < 0 && first_idx(&f, R38, R38 + 0x1c000) < 0);

	/* 4. down partB: golden order AHB clock -> resets -> clamp; row 2 / 38 untouched */
	mkcfg(&f, &ops, &c);
	setr(&f, R39, 0x1b); setr(&f, R39 + 0x2c, 0); setr(&f, R39 + 8, 1);
	CHECK(tb_phy_cio_init(&p, &c) == TB_OK);
	CHECK(tb_phy_cio_down_partb(&p) == TB_OK);
	CHECK(match(&f, golden_downb, NGDB, 0));
	CHECK(f.viol == 0 && first_idx(&f, R2, R2 + 0x4000) < 0 && first_idx(&f, R38, R38 + 0x1c000) < 0);

	/* 5. down partB with a stuck ack: reports the timeout but still asserts resets and clamp */
	mkcfg(&f, &ops, &c);
	setr(&f, R39, 0x1b);
	f.fail_ack_hi = 1;
	CHECK(tb_phy_cio_init(&p, &c) == TB_OK);
	r = tb_phy_cio_down_partb(&p);
	CHECK(r == TB_ERR_TIMEOUT && p.fail_step && strcmp(p.fail_step, "S2p") == 0);
	CHECK(getr(&f, R39) == 0x4);

	/* 6. probe reads only R39+0 and R39+4 */
	{
		struct { uint32_t ctrl; int ack, want; } cs[] = {
			{ 0x04, 0, TB_PHY_OFF }, { 0x1b, 1, TB_PHY_UP }, { 0x1b, 0, TB_PHY_PARTIAL },
			{ 0x0b, 1, TB_PHY_PARTIAL }, { 0x00, 0, TB_PHY_PARTIAL }, { 0x03, 1, TB_PHY_PARTIAL }
		};
		for (i = 0; i < (int)(sizeof cs / sizeof cs[0]); i++) {
			int j, ok = 1;
			mkcfg(&f, &ops, &c);
			setr(&f, R39, cs[i].ctrl);
			CHECK(tb_phy_cio_init(&p, &c) == TB_OK);
			f.force_stat = cs[i].ack ? 3 : 0;
			CHECK(tb_phy_cio_probe(&p) == (enum tb_phy_cio_state)cs[i].want);
			for (j = 0; j < f.nev; j++)
				if (f.ev[j].k != E_R || (f.ev[j].a != R39 && f.ev[j].a != R39 + 4)) ok = 0;
			CHECK(ok && f.nev == 2);
		}
	}

	/* 7. restart from a partial state: no row 2 / 38 access before the new A8; partA hook not used */
	mkcfg(&f, &ops, &c);
	setr(&f, R39, 0x0b); /* aborted after AHB reset release */
	CHECK(tb_phy_cio_init(&p, &c) == TB_OK);
	CHECK(tb_phy_cio_restart(&p, 0) == TB_OK);
	{
		/* find the first row-2 access and the A8 write that follows the teardown (the last bit3-setting write of R39) */
		int r2 = first_idx(&f, R2, R2 + 0x4000), a8 = -1;
		for (i = 0; i < f.nev; i++)
			if (f.ev[i].k == E_W && f.ev[i].a == R39 && f.ev[i].v == 0xb) a8 = i;
		CHECK(r2 > a8 && a8 >= 0);
		CHECK(f.hook_parta == 0 && f.hook_mxoff == 1 && f.hook_mxon == 1);
	}

	/* 8. restart from OFF: no teardown, straight up */
	mkcfg(&f, &ops, &c);
	CHECK(tb_phy_cio_init(&p, &c) == TB_OK);
	CHECK(tb_phy_cio_restart(&p, 1) == TB_OK);
	CHECK(f.hook_mxoff == 0 && match(&f, golden_up, NGUP, 0));

	/* 9. restart from UP: full down (partA hook, 200 us, MBI power down) then up */
	mkcfg(&f, &ops, &c);
	setr(&f, R39, 0x1b); setr(&f, R39 + 0x2c, 0);
	{
		/* make the fake report ctrl bits 0,1 acked: it derives them from ctrl, so 0x1b is UP */
		CHECK(tb_phy_cio_init(&p, &c) == TB_OK);
		f.force_stat = 3; /* R39+4 acks of an UP phy */
		f.powerup_done = 1; /* the fake models the hardware: after a real powerup the rows are readable */
		CHECK(tb_phy_cio_restart(&p, 0) == TB_OK);
		CHECK(f.hook_parta == 1 && f.hook_down == 1 && f.hook_mxoff == 1);
		{ int dd = 0; for (i = 0; i < f.nev; i++) if (f.ev[i].k == E_D && f.ev[i].v == 200) dd = 1; CHECK(dd); }
	}

	/* 10. configuration guards: phy 0 (debug link) and phy 3 are refused */
	mkcfg(&f, &ops, &c);
	c.phy_index = 0; CHECK(tb_phy_cio_init(&p, &c) == TB_ERR_INVAL);
	c.phy_index = 3; CHECK(tb_phy_cio_init(&p, &c) == TB_ERR_INVAL);
	c.phy_index = 2; CHECK(tb_phy_cio_init(&p, &c) == TB_OK);

	/* 11. E1 downspread only with the boot-arg */
	mkcfg(&f, &ops, &c);
	c.downspread_disable = 1;
	c.row_pa[9] = 0x2ab003800ull; c.row_pa[10] = 0x2ab003a00ull;
	CHECK(tb_phy_cio_init(&p, &c) == TB_OK);
	CHECK(tb_phy_cio_up(&p, 0) == TB_OK);
	CHECK(first_idx(&f, 0x2ab003800ull + 0xa0, 0x2ab003800ull + 0xa4) > 0 && first_idx(&f, 0x2ab003a00ull + 0xe0, 0x2ab003a00ull + 0xe4) > 0);

	printf("test_phy_cio_seq: %s (%d failure(s))\n", fails ? "FAIL" : "ok", fails);
	return fails ? 1 : 0;
}
