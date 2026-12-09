/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
// TB_SOURCES: dp_phyclk.c tbdp_allow_t6050.c tbsvc_allow.c tbsvc_allow_t6050.c
/* Host test of dp_phyclk.c (the PCLK1 clock of a DP tunnel). Goldens typed from the static RE (S1a 5.5, S15 1.4.7), not from the
 * code: rate -> ClkGenSOC source, the bits that may change, the polls and their ceilings, the gate check before any write. Every
 * access the code makes is also run through the DP video allow-list (tbdp_access_check) with the state of a `tb dpx link` stage. */
#include <stdio.h>
#include <string.h>
#include "dp_phyclk.h"
#include "tbdp_allow.h"

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)
#define CHECKEQ(a, b) do { unsigned long long a_ = (a), b_ = (b); if (a_ != b_) { printf("FAIL line %d: %s = 0x%llx, want 0x%llx\n", __LINE__, #a, a_, b_); fails++; } } while (0)

#define CLK 0x280000000ull
#define CFG 0x2ab200000ull

struct fake {
	uint64_t a[32]; uint32_t v[32]; int n;
	uint64_t wa[32]; uint32_t wv[32]; int nw;
	uint64_t pa[8]; uint32_t pmask[8], pwant[8], pus[8]; int np;
	int follow;  /* 1: the busy bit clears and the status follows the enable */
	int nacc;    /* every read32 / write32 / poll32 */
	int refused; /* accesses the allow-list refused */
	uint16_t st[TBSVC_NPORTS + 1];
};
static int slot(struct fake *f, uint64_t a)
{
	int i;
	for (i = 0; i < f->n; i++) if (f->a[i] == a) return i;
	f->a[f->n] = a; f->v[f->n] = 0; return f->n++;
}
static void setr(struct fake *f, uint64_t a, uint32_t v) { f->v[slot(f, a)] = v; }
static uint32_t getr(struct fake *f, uint64_t a) { return f->v[slot(f, a)]; }
static void allow(struct fake *f, uint64_t a, unsigned acc)
{
	if (tbdp_access_check(f->st, a, 4, acc, NULL) != TBSVC_OK) {
		printf("refused 0x%llx acc %u\n", (unsigned long long)a, acc);
		f->refused++;
	}
}
static uint32_t f_rd(void *c, uint64_t a) { struct fake *f = c; f->nacc++; allow(f, a, TBSVC_ACC_R); return getr(f, a); }
static void f_wr(void *c, uint64_t a, uint32_t v)
{
	struct fake *f = c;
	f->nacc++;
	allow(f, a, TBSVC_ACC_W);
	f->wa[f->nw] = a; f->wv[f->nw++] = v;
	setr(f, a, v);
	if (f->follow && a == CFG + 0x18) setr(f, CFG + 0x1c, (getr(f, CFG + 0x1c) & ~0x102u) | (v & 0x102u));
	if (f->follow && (a == CLK + 0x58 || a == CLK + 0x5c)) setr(f, a, v & ~(1u << 30));
}
static int f_poll(void *c, uint64_t a, uint32_t m, uint32_t w, uint32_t us)
{
	struct fake *f = c;
	f->nacc++;
	allow(f, a, TBSVC_ACC_R);
	f->pa[f->np] = a; f->pmask[f->np] = m; f->pwant[f->np] = w; f->pus[f->np++] = us;
	return (getr(f, a) & m) == w ? TB_OK : TB_ERR_TIMEOUT;
}
static struct tb_ops ops = {.read32 = f_rd, .write32 = f_wr, .poll32 = f_poll};
static const struct tb_pclk_cfg cfg = {1, CLK, CFG, {0x2883000b8ull, 0x2883000c0ull, 0x2883000c8ull, 0x2883000d0ull}};

static void reset(struct fake *f)
{
	memset(f, 0, sizeof *f);
	f->follow = 1;
	f->st[2] = TBSVC_PRE_ATC_PS | TBSVC_PRE_TUNNEL;
	setr(f, 0x2883000b8ull, 0x2ff);    /* H0: ACTUAL f TARGET f + bit 9 */
	setr(f, CLK + 0x58, 0x80100000u);  /* H0: src 0, b31 b20 set */
	setr(f, CFG + 0x14, 0xa5a5f007u);  /* other switches' fields set: must be kept */
	setr(f, CFG + 0x18, 0x00408100u);
	setr(f, CFG + 0x1c, 0x00408100u);
	ops.ctx = f;
}

int main(void)
{
	static struct fake f;
	static const unsigned rates[][2] = {{0x06, 10}, {0x0a, 9}, {0x14, 8}, {0x1e, 7}};
	unsigned i;

	for (i = 0; i < 4; i++)
		CHECKEQ(tb_dp_pclk_src(rates[i][0]), rates[i][1]);
	CHECKEQ(tb_dp_pclk_src(0), 0);
	CHECKEQ(tb_dp_pclk_src(0x81), 0);
	CHECKEQ(tb_dp_pclk_src(0x84), 0);
	CHECKEQ(tb_dp_pclk_src_addr(&cfg, 1), 0x280000058ull);
	CHECKEQ(tb_dp_pclk_src_addr(&cfg, 4), 0x280000064ull);

	/* HBR3: source 7 with [31:28] and [23:0] kept, b30 polled 8 ms; switch 1 on, UHBR off, other fields kept; status polled 5 ms */
	reset(&f);
	CHECKEQ(tb_dp_phyclk_set(&ops, &cfg, 1, 0x1e), TB_OK);
	CHECKEQ(f.nw, 3);
	CHECKEQ(f.wa[0], CLK + 0x58); CHECKEQ(f.wv[0], 0x87100000u);
	CHECKEQ(f.wa[1], CFG + 0x14); CHECKEQ(f.wv[1], (0xa5a5f007u & ~0x1007u) | 1u);
	CHECKEQ(f.wa[2], CFG + 0x18); CHECKEQ(f.wv[2], 0x00408102u);
	CHECKEQ(f.np, 2);
	CHECKEQ(f.pa[0], CLK + 0x58); CHECKEQ(f.pmask[0], 1u << 30); CHECKEQ(f.pwant[0], 0); CHECKEQ(f.pus[0], 8000);
	CHECKEQ(f.pa[1], CFG + 0x1c); CHECKEQ(f.pmask[1], 2); CHECKEQ(f.pwant[1], 2); CHECKEQ(f.pus[1], 5000);
	CHECKEQ(f.refused, 0);


	/* W5: pclk 2 (dpin1): source word at +0x5c, SWITCH2 select [5:3] = 2 (on) / 7 (off), UHBR b13 off, enable and status b8; the fields of the other switches are kept */
	reset(&f);
	setr(&f, 0x2883000c0ull, 0x2ff);
	setr(&f, CLK + 0x5c, 0x80100000u);
	setr(&f, CFG + 0x14, 0xa5a5f007u);
	setr(&f, CFG + 0x18, 0x00400002u);
	setr(&f, CFG + 0x1c, 0x00400002u);
	CHECKEQ(tb_dp_phyclk_set(&ops, &cfg, 2, 0x1e), TB_OK);
	CHECKEQ(f.nw, 3);
	CHECKEQ(f.wa[0], CLK + 0x5c); CHECKEQ(f.wv[0], 0x87100000u);
	CHECKEQ(f.wa[1], CFG + 0x14); CHECKEQ(f.wv[1], (0xa5a5f007u & ~(0x38u | 0x2000u)) | (2u << 3));
	CHECKEQ(f.wa[2], CFG + 0x18); CHECKEQ(f.wv[2], 0x00400102u);
	CHECKEQ(f.np, 2);
	CHECKEQ(f.pa[0], CLK + 0x5c); CHECKEQ(f.pmask[0], 1u << 30); CHECKEQ(f.pus[0], 8000);
	CHECKEQ(f.pa[1], CFG + 0x1c); CHECKEQ(f.pmask[1], 0x100); CHECKEQ(f.pwant[1], 0x100); CHECKEQ(f.pus[1], 5000);
	reset(&f);
	setr(&f, 0x2883000c0ull, 0x2ff);
	setr(&f, CFG + 0x14, 0x0000e010u);
	setr(&f, CFG + 0x18, 0x00400102u);
	setr(&f, CFG + 0x1c, 0x00400102u);
	CHECKEQ(tb_dp_phyclk_set(&ops, &cfg, 2, 0), TB_OK);
	CHECKEQ(f.nw, 2);
	CHECKEQ(f.wa[0], CFG + 0x14); CHECKEQ(f.wv[0], (0x0000e010u & ~(0x38u | 0x2000u)) | (7u << 3));
	CHECKEQ(f.wa[1], CFG + 0x18); CHECKEQ(f.wv[1], 0x00400002u);
	CHECKEQ(f.pwant[0], 0);

	/* every other rate: only [27:24] of the source changes */
	for (i = 0; i < 4; i++) {
		reset(&f);
		setr(&f, CLK + 0x58, 0xffffffffu & ~(1u << 30));
		CHECKEQ(tb_dp_phyclk_set(&ops, &cfg, 1, rates[i][0]), TB_OK);
		CHECKEQ(f.wv[0], (0xbfffffffu & ~0x0f000000u) | (rates[i][1] << 24));
	}

	/* rate 0: the switch off, no source write */
	reset(&f);
	setr(&f, CFG + 0x14, 0x1001u);
	setr(&f, CFG + 0x18, 0x2u);
	setr(&f, CFG + 0x1c, 0x2u);
	CHECKEQ(tb_dp_phyclk_set(&ops, &cfg, 1, 0), TB_OK);
	CHECKEQ(f.nw, 2);
	CHECKEQ(f.wa[0], CFG + 0x14); CHECKEQ(f.wv[0], 0x7u);
	CHECKEQ(f.wa[1], CFG + 0x18); CHECKEQ(f.wv[1], 0x0u);
	CHECKEQ(f.np, 1); CHECKEQ(f.pwant[0], 0);
	CHECKEQ(f.refused, 0);
	/* init of a tunnel = rate 0 */
	reset(&f);
	CHECKEQ(tb_dp_phyclk_init_tunnel(&ops, &cfg, 1), TB_OK);
	CHECKEQ(f.nw, 2);

	/* timeouts: nothing written after them */
	reset(&f);
	f.follow = 0;
	setr(&f, CLK + 0x58, 0xc0000000u); /* busy stays set */
	CHECKEQ(tb_dp_phyclk_set(&ops, &cfg, 1, 0x14), TB_PCLK_ERR_SRC);
	CHECKEQ(f.nw, 1);
	reset(&f);
	f.follow = 0;
	CHECKEQ(tb_dp_phyclk_set(&ops, &cfg, 1, 0x14), TB_PCLK_ERR_SW); /* status never follows (source busy clears by hand) */
	CHECKEQ(f.nw, 3);

	/* refusals before any write */
	reset(&f);
	setr(&f, 0x2883000b8ull, 0x20f); /* ACTUAL 0 */
	CHECKEQ(tb_dp_phyclk_set(&ops, &cfg, 1, 0x1e), TB_PCLK_ERR_GATE);
	CHECKEQ(tb_dp_phyclk_set(&ops, &cfg, 1, 0), TB_PCLK_ERR_GATE);
	CHECKEQ(f.nw, 0);
	reset(&f);
	CHECKEQ(tb_dp_phyclk_set(&ops, &cfg, 3, 0x1e), TB_ERR_INVAL);
	CHECKEQ(tb_dp_phyclk_set(&ops, &cfg, 0, 0x1e), TB_ERR_INVAL);
	CHECKEQ(tb_dp_phyclk_set(&ops, &cfg, 1, 0x81), TB_PCLK_ERR_RATE);
	CHECKEQ(tb_dp_phyclk_set(&ops, &cfg, 1, 0x84), TB_PCLK_ERR_RATE);
	CHECKEQ(tb_dp_phyclk_set(&ops, &cfg, 1, 0x1f), TB_PCLK_ERR_RATE);
	CHECKEQ(f.nw, 0);
	{
		struct tb_pclk_cfg c0 = cfg;

		c0.atc = 0;
		CHECKEQ(tb_dp_phyclk_set(&ops, &c0, 1, 0x1e), TB_ERR_INVAL);
		CHECKEQ(tb_dp_pclk_src_addr(&c0, 1), 0);
	}
	CHECKEQ(f.nw, 0);

	/* resumable job: the write log of start + steps equals tb_dp_phyclk_set's, no call exceeds its access budget (start 3, step 2),
	 * and the job never polls */
	{
		static const unsigned jr[] = {0, 0x06, 0x0a, 0x14, 0x1e};
		static struct fake g;
		unsigned k, n, m;

		for (k = 0; k < 5; k++) {
			struct tb_pclk_job j;
			int r;

			reset(&g);
			CHECKEQ(tb_dp_phyclk_set(&ops, &cfg, 1, jr[k]), TB_OK);
			f = g;
			reset(&g);
			g.follow = 1;
			ops.ctx = &g;
			r = tb_dp_phyclk_start(&ops, &cfg, &j, 1, jr[k], 1000);
			CHECKEQ(r, TB_PCLK_PENDING);
			CHECK(g.nacc <= 3);
			for (n = 0; n < 8 && r == TB_PCLK_PENDING; n++) {
				m = g.nacc;
				r = tb_dp_phyclk_step(&ops, &cfg, &j, 1000 + 10 * n);
				CHECK(g.nacc - (int)m <= 2);
			}
			CHECKEQ(r, TB_OK);
			CHECKEQ(g.np, 0);
			CHECKEQ(g.refused, 0);
			CHECKEQ(g.nw, f.nw);
			for (n = 0; n < (unsigned)f.nw && n < (unsigned)g.nw; n++) {
				CHECKEQ(g.wa[n], f.wa[n]);
				CHECKEQ(g.wv[n], f.wv[n]);
			}
			CHECKEQ(tb_dp_phyclk_step(&ops, &cfg, &j, 99999), TB_OK); /* DONE stays DONE, no access */
		}
	}

	/* job: busy b30 held past 8 ms -> ERR_SRC, then nothing is written, not even by later steps */
	{
		static struct fake g;
		struct tb_pclk_job j;
		int nw;

		reset(&g);
		g.follow = 0;
		setr(&g, CLK + 0x58, 0xc0000000u);
		CHECKEQ(tb_dp_phyclk_start(&ops, &cfg, &j, 1, 0x14, 5000), TB_PCLK_PENDING);
		CHECKEQ(g.nw, 1);
		CHECKEQ(j.deadline_us, 5000 + 8000);
		CHECKEQ(tb_dp_phyclk_step(&ops, &cfg, &j, 5000 + 7999), TB_PCLK_PENDING);
		CHECKEQ(tb_dp_phyclk_step(&ops, &cfg, &j, 5000 + 8000), TB_PCLK_ERR_SRC);
		nw = g.nw;
		CHECKEQ(tb_dp_phyclk_step(&ops, &cfg, &j, 90000), TB_PCLK_ERR_SRC);
		CHECKEQ(g.nw, nw);
		CHECKEQ(g.nw, 1);
	}

	/* job: +0x1c never follows -> ERR_SW after 5 ms from the enable write, no write after */
	{
		static struct fake g;
		struct tb_pclk_job j;
		int r, n;

		reset(&g);
		g.follow = 0;
		setr(&g, CLK + 0x58, 0x80100000u);
		setr(&g, CFG + 0x1c, 0);
		CHECKEQ(tb_dp_phyclk_start(&ops, &cfg, &j, 1, 0x14, 0), TB_PCLK_PENDING);
		CHECKEQ(tb_dp_phyclk_step(&ops, &cfg, &j, 100), TB_PCLK_PENDING); /* source idle */
		CHECKEQ(tb_dp_phyclk_step(&ops, &cfg, &j, 200), TB_PCLK_PENDING); /* SEL */
		CHECKEQ(tb_dp_phyclk_step(&ops, &cfg, &j, 300), TB_PCLK_PENDING); /* EN, deadline 5300 */
		CHECKEQ(j.deadline_us, 300 + 5000);
		CHECKEQ(g.nw, 3);
		CHECKEQ(tb_dp_phyclk_step(&ops, &cfg, &j, 5299), TB_PCLK_PENDING);
		r = tb_dp_phyclk_step(&ops, &cfg, &j, 5300);
		CHECKEQ(r, TB_PCLK_ERR_SW);
		for (n = 0; n < 3; n++)
			CHECKEQ(tb_dp_phyclk_step(&ops, &cfg, &j, 9000), TB_PCLK_ERR_SW);
		CHECKEQ(g.nw, 3);
		CHECKEQ(g.np, 0);
	}

	/* job: refusals with zero accesses (and zero writes on a closed gate: one read of the gate) */
	{
		static struct fake g;
		struct tb_pclk_job j;
		struct tb_pclk_cfg c0 = cfg;

		reset(&g);
		setr(&g, 0x2883000b8ull, 0x20f);
		CHECKEQ(tb_dp_phyclk_start(&ops, &cfg, &j, 1, 0x1e, 0), TB_PCLK_ERR_GATE);
		CHECKEQ(g.nw, 0);
		CHECKEQ(tb_dp_phyclk_step(&ops, &cfg, &j, 1), TB_PCLK_ERR_GATE);
		CHECKEQ(g.nw, 0);
		reset(&g);
		CHECKEQ(tb_dp_phyclk_start(&ops, &cfg, &j, 3, 0x1e, 0), TB_ERR_INVAL);
		CHECKEQ(tb_dp_phyclk_start(&ops, &cfg, &j, 0, 0x1e, 0), TB_ERR_INVAL);
		CHECKEQ(tb_dp_phyclk_start(&ops, &cfg, &j, 1, 0x81, 0), TB_PCLK_ERR_RATE);
		CHECKEQ(tb_dp_phyclk_start(&ops, &cfg, &j, 1, 0x84, 0), TB_PCLK_ERR_RATE);
		c0.atc = 0;
		CHECKEQ(tb_dp_phyclk_start(&ops, &c0, &j, 1, 0x1e, 0), TB_ERR_INVAL);
		CHECKEQ(tb_dp_phyclk_step(&ops, &c0, &j, 1), TB_ERR_INVAL);
		CHECKEQ(g.nacc, 0);
		CHECKEQ(g.nw, 0);
	}

	/* atc 2: the addresses of the W0 read (ClkGenSOC 0x280000068, atc-phy2 r39 0x383200000, PS 0x2883000d8..f0) */
	{
		static const struct tb_pclk_cfg c2 = {2, CLK, 0x383200000ull, {0x2883000d8ull, 0x2883000e0ull, 0x2883000e8ull, 0x2883000f0ull}};
		static struct fake g;
		struct tb_pclk_job j;
		int r, n;

		CHECKEQ(tb_dp_pclk_src_addr(&c2, 1), 0x280000068ull);
		CHECKEQ(tb_dp_pclk_src_addr(&c2, 4), 0x280000074ull);
		memset(&g, 0, sizeof g);
		ops.ctx = &g;
		setr(&g, 0x2883000d8ull, 0x2ff);
		setr(&g, 0x280000068ull, 0x80100000u);
		g.follow = 0;
		r = tb_dp_phyclk_start(&ops, &c2, &j, 1, 0x1e, 0);
		for (n = 0; n < 8 && r == TB_PCLK_PENDING; n++) {
			if (n == 3)
				setr(&g, 0x38320001cull, 2); /* the status follows */
			r = tb_dp_phyclk_step(&ops, &c2, &j, 10 * n);
		}
		CHECKEQ(r, TB_OK);
		CHECKEQ(g.nw, 3);
		CHECKEQ(g.wa[0], 0x280000068ull);
		CHECKEQ(g.wv[0], 0x87100000u);
		CHECKEQ(g.wa[1], 0x383200014ull);
		CHECKEQ(g.wa[2], 0x383200018ull);
		CHECKEQ(g.wv[2], 2);
		CHECKEQ(g.np, 0);
	}

	/* the allow-list: without the tunnel bit the writes are refused there (the code itself does not know the state) */
	reset(&f);
	f.st[2] = TBSVC_PRE_ATC_PS;
	tb_dp_phyclk_set(&ops, &cfg, 1, 0x1e);
	CHECK(f.refused == 3);

	if (fails)
		printf("test_dp_phyclk: %d failures\n", fails);
	return fails != 0;
}
