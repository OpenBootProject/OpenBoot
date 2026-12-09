/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
// TB_SOURCES: tb_pmgr_ps.c
/* pmgr_ps host test: PMGR PS service against a fake PMGR.
 * GOLDEN DATA: every expected value below is typed by hand from observed behaviour, never
 * produced by the code under test:
 *  - the replay transcript is a raw capture of PS register writes (seven words);
 *  - device ids / PS addresses / parents are rows of the SoC PMGR device table
 *    (FAB0_PIOGW 49, FAB3_SOC 50, FAB5_SOC 52 are added by hand);
 *  - CIO reconfig register / bits; pmVC values; hand-computed words: see each case. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "tb_pmgr_ps.h"

enum { EV_W, EV_SMC, EV_POLL };
struct ev { int t; uint64_t a; uint32_t v, mask, to; };

#define NWORDS 16
struct fake {
	uint64_t addr[NWORDS];
	uint32_t word[NWORDS];
	int n;
	int stuck_actual;      /* PS words never reach ACTUAL */
	int stuck_busy;        /* reconfig busy bit never clears */
	uint32_t reconfig_val;
	uint64_t reconfig_addr;
	struct ev ev[256];
	int nev;
	int smc_fail;
};

static int idx(struct fake *f, uint64_t a)
{
	int i;
	for (i = 0; i < f->n; i++) if (f->addr[i] == a) return i;
	return -1;
}
static void add(struct fake *f, uint64_t a, uint32_t v) { f->addr[f->n] = a; f->word[f->n++] = v; }
static void push(struct fake *f, int t, uint64_t a, uint32_t v, uint32_t m, uint32_t to)
{
	if (f->nev < 256) { f->ev[f->nev].t = t; f->ev[f->nev].a = a; f->ev[f->nev].v = v;
			    f->ev[f->nev].mask = m; f->ev[f->nev].to = to; f->nev++; }
}

static uint32_t f_read(void *c, uint64_t a)
{
	struct fake *f = c; int i;
	if (a == f->reconfig_addr) return f->reconfig_val;
	i = idx(f, a);
	if (i < 0) { fprintf(stderr, "read of unmodelled %llx\n", (unsigned long long)a); exit(90); }
	return f->word[i];
}
static void f_write(void *c, uint64_t a, uint32_t v)
{
	struct fake *f = c; int i;
	push(f, EV_W, a, v, 0, 0);
	if (a == f->reconfig_addr) { f->reconfig_val |= (v << 1); return; } /* busy = trigger << 1 */
	i = idx(f, a);
	if (i < 0) { fprintf(stderr, "write to unmodelled %llx\n", (unsigned long long)a); exit(91); }
	{
		/* hardware model: ACTUAL follows TARGET, bits 9:8 are sticky and set when TARGET < f */
		uint32_t old = f->word[i], tgt = v & 0xf;
		uint32_t act = f->stuck_actual ? (old & 0xf0) : tgt << 4;
		uint32_t sticky = (old & 0x300) | (tgt < 0xf ? 0x300 : 0);
		f->word[i] = (v & ~0xf0u & ~0x300u) | act | sticky;
	}
}
static int f_poll(void *c, uint64_t a, uint32_t m, uint32_t w, uint32_t to)
{
	struct fake *f = c;
	push(f, EV_POLL, a, w, m, to);
	if (a == f->reconfig_addr) {
		if (f->stuck_busy) return (f->reconfig_val & m) == w ? TB_OK : TB_ERR_TIMEOUT;
		f->reconfig_val &= ~m; /* the cluster completes during the wait */
		return TB_OK;
	}
	return (f_read(c, a) & m) == w ? TB_OK : TB_ERR_TIMEOUT;
}
static void f_delay(void *c, uint32_t us) { (void)c; (void)us; }
static void *f_alloc(void *c, size_t n) { (void)c; return malloc(n); }
static void f_free(void *c, void *p) { (void)c; free(p); }
static int f_smc(void *c, uint32_t key, uint32_t val)
{
	struct fake *f = c;
	push(f, EV_SMC, key, val, 0, 0);
	return f->smc_fail ? TB_ERR_INVAL : TB_OK;
}

static const struct pmgr_dev DEVS[] = {
	{ 49, 0x18, 0, 0, { 0 }, 0 },                      /* FAB0_PIOGW critical no_ps */
	{ 50, 0x18, 0, 1, { 49 }, 0 },                     /* FAB3_SOC critical no_ps */
	{ 52, 0x08, 0, 1, { 49 }, 0x2806001f0ull },        /* FAB5_SOC critical */
	{ 55, 0x02, 0, 1, { 50 }, 0x280600208ull },        /* ATC0_COMMON */
	{ 56, 0x02, 0, 1, { 50 }, 0x280600210ull },        /* ATC1_COMMON */
	{ 63, 0x02, 0, 1, { 52 }, 0x280600248ull },        /* AUSS */
	{ 72, 0x00, 0, 1, { 56 }, 0x280600290ull },        /* ATC1_CIO */
	{ 96, 0x00, 0, 1, { 72 }, 0x280600350ull },        /* ATC1_CIO_PCIE */
	{ 97, 0x00, 0, 1, { 72 }, 0x280600358ull },        /* ATC1_CIO_USB */
	{ 98, 0x00, 0, 2, { 72, 63 }, 0x280600360ull },    /* ATC1_CIO_AUSS */
	{ 260, 0x00, PMGR_KIND_USB_AON, 0, { 0 }, 0x288300148ull }, /* ATC0_USB_AON */
	{ 261, 0x00, 0, 2, { 55, 260 }, 0x288300150ull },  /* ATC0_USB */
	{ 263, 0x00, PMGR_KIND_USB_AON, 0, { 0 }, 0x288300160ull }, /* ATC1_USB_AON */
	{ 264, 0x00, 0, 2, { 56, 263 }, 0x288300168ull },  /* ATC1_USB */
	{ 601, 0x10, 0, 0, { 0 }, 0 },                     /* CIO0_RECONFIG_V no_ps */
	{ 602, 0x10, 0, 0, { 0 }, 0 },                     /* CIO1_RECONFIG_V */
};
#define ND (sizeof(DEVS) / sizeof(DEVS[0]))
#define RECONF 0x280620060ull

static struct tb_ops OPS(struct fake *f)
{
	struct tb_ops o = { f, f_read, f_write, f_poll, f_delay, f_alloc, f_free, NULL, f_smc };
	return o;
}
static struct pmgr_cfg CFG(int vdd)
{
	struct pmgr_cfg c = { DEVS, ND, RECONF, 601, 2, vdd };
	return c;
}
static void fresh(struct fake *f)
{
	memset(f, 0, sizeof(*f));
	f->reconfig_addr = RECONF;
	add(f, 0x2806001f0ull, 0x0f0003ff); /* FAB5_SOC, from the transcript */
	add(f, 0x280600208ull, 0x00000300); /* ATC0_COMMON (not in the transcript: assumed off) */
	add(f, 0x280600210ull, 0x000003ff); /* ATC1_COMMON */
	add(f, 0x280600248ull, 0x00000300); /* AUSS */
	add(f, 0x280600290ull, 0x00000300); /* ATC1_CIO */
	add(f, 0x280600350ull, 0x00000300);
	add(f, 0x280600358ull, 0x00000300);
	add(f, 0x280600360ull, 0x00000300);
	add(f, 0x288300148ull, 0x000002ff); /* USB_AON: on at handoff (RAW F9R) */
	add(f, 0x288300150ull, 0x00000300);
	add(f, 0x288300160ull, 0x000002ff);
	add(f, 0x288300168ull, 0x00000300);
}

static int fails;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)
static int nwrites(struct fake *f) { int i, n = 0; for (i = 0; i < f->nev; i++) n += f->ev[i].t == EV_W; return n; }
static const struct ev *nth_w(struct fake *f, int k)
{
	int i;
	for (i = 0; i < f->nev; i++) if (f->ev[i].t == EV_W && k-- == 0) return &f->ev[i];
	return NULL;
}

/* 1. pure rule, hand-computed */
static void t_rule(void)
{
	CHECK(pmgr_ps_next_word(0x00000300, 0xf) == 0x0000000f);      /* 0x300 & 0xfffffcf0 = 0 */
	CHECK(pmgr_ps_next_word(0x000003ff, 0x0) == 0x000003f0);      /* 0x0f0 | 0x300 */
	CHECK(pmgr_ps_next_word(0x0f0003ff, 0xf) == 0x0f0000ff);      /* 0x0f0000f0 | f */
	CHECK(pmgr_ps_next_word(0x000003ff, 0x4) == 0x000003f4);      /* want < f ORs 0x300 */
	CHECK(pmgr_ps_next_word(0x40000400, 0xf) == 0x4000040f);      /* busy bits survive the write (step 5 clears them) */
}

/* 2. replay of the captured sequence: seven words, five switched 0x300 -> 0xf, readback 0x3ff */
static void t_replay(void)
{
	struct fake f; struct tb_ops o; struct pmgr_cfg c; struct pmgr *p;
	static const uint64_t want_addr[5] = { 0x280600290ull, 0x280600350ull, 0x280600358ull,
					       0x280600248ull, 0x280600360ull };
	int i;

	fresh(&f); o = OPS(&f); c = CFG(0);
	CHECK(pmgr_create(&o, &c, &p) == TB_OK);
	/* the transcript's request order: cio_pcie, cio_usb, cio_auss (each pulls its closure) */
	CHECK(pmgr_acquire(p, 96, PMGR_RUN) == TB_OK);
	CHECK(pmgr_acquire(p, 97, PMGR_RUN) == TB_OK);
	CHECK(pmgr_acquire(p, 98, PMGR_RUN) == TB_OK);
	CHECK(nwrites(&f) == 5);                 /* ATC1_COMMON (0x3ff) and FAB5_SOC (0x0f0003ff) not written */
	for (i = 0; i < 5; i++) {
		const struct ev *e = nth_w(&f, i);
		CHECK(e && e->a == want_addr[i]);
		CHECK(e && e->v == 0x0000000f);  /* "write 0x00000300 -> 0x0000000f" */
	}
	CHECK(f.word[idx(&f, 0x280600290ull)] == 0x000003ff);
	CHECK(f.word[idx(&f, 0x280600350ull)] == 0x000003ff);
	CHECK(f.word[idx(&f, 0x280600358ull)] == 0x000003ff);
	CHECK(f.word[idx(&f, 0x280600248ull)] == 0x000003ff);
	CHECK(f.word[idx(&f, 0x280600360ull)] == 0x000003ff);
	CHECK(f.word[idx(&f, 0x280600210ull)] == 0x000003ff); /* untouched */
	CHECK(f.word[idx(&f, 0x2806001f0ull)] == 0x0f0003ff); /* untouched */
	CHECK(pmgr_nonfatal_timeouts(p) == 0);
	pmgr_destroy(p);
}

/* 3. refcounts, parent closure and the way back to off) */
static void t_refs(void)
{
	struct fake f; struct tb_ops o; struct pmgr_cfg c; struct pmgr *p;

	fresh(&f); o = OPS(&f); c = CFG(0);
	CHECK(pmgr_create(&o, &c, &p) == TB_OK);
	CHECK(pmgr_acquire(p, 97, PMGR_RUN) == TB_OK);
	CHECK(pmgr_acquire(p, 97, PMGR_RUN) == TB_OK);   /* second ref: no write */
	CHECK(nwrites(&f) == 2);                        /* ATC1_CIO then ATC1_CIO_USB; parents first */
	CHECK(nth_w(&f, 0)->a == 0x280600290ull && nth_w(&f, 1)->a == 0x280600358ull);
	CHECK(pmgr_release(p, 97, PMGR_RUN) == TB_OK);
	CHECK(nwrites(&f) == 2);                        /* still referenced */
	CHECK(pmgr_release(p, 97, PMGR_RUN) == TB_OK);
	CHECK(nwrites(&f) == 5);                        /* child off first, then each parent in turn */
	CHECK(nth_w(&f, 2)->a == 0x280600358ull && nth_w(&f, 3)->a == 0x280600290ull &&
	      nth_w(&f, 4)->a == 0x280600210ull);   /* ATC1_COMMON too: it was 0x3ff but we held a ref */
	CHECK(nth_w(&f, 2)->v == 0x000003f0);           /* (0x3ff & 0xfffffcf0) | 0x300 */
	CHECK(pmgr_level(p, 97) == 0 && pmgr_level(p, 72) == 0);
	CHECK(pmgr_level(p, 56) == 0);                  /* ATC1_COMMON back to off: was 0x3ff at start but we took a ref */
	CHECK(pmgr_release(p, 97, PMGR_RUN) == TB_ERR_INVAL); /* underflow refused */
	CHECK(pmgr_acquire(p, 9999, PMGR_RUN) == TB_ERR_INVAL);
	/* clock-only reference is level 4 and independent of the run count) */
	CHECK(pmgr_acquire(p, 63, PMGR_CLOCK) == TB_OK);
	CHECK(pmgr_level(p, 63) == 4);
	CHECK(pmgr_acquire(p, 63, PMGR_RUN) == TB_OK);
	CHECK(pmgr_level(p, 63) == 0xf);
	CHECK(pmgr_release(p, 63, PMGR_RUN) == TB_OK);
	CHECK(pmgr_level(p, 63) == 4);
	pmgr_destroy(p);
}

/* 4. critical devices are never switched off */
static void t_critical(void)
{
	struct fake f; struct tb_ops o; struct pmgr_cfg c; struct pmgr *p; int before;

	fresh(&f); o = OPS(&f); c = CFG(0);
	CHECK(pmgr_create(&o, &c, &p) == TB_OK);
	CHECK(pmgr_acquire(p, 63, PMGR_RUN) == TB_OK);  /* parent FAB5_SOC is critical, already f */
	CHECK(pmgr_level(p, 52) == 0xf);
	before = nwrites(&f);
	CHECK(pmgr_release(p, 63, PMGR_RUN) == TB_OK);
	CHECK(nwrites(&f) == before + 1);               /* AUSS only */
	CHECK(pmgr_level(p, 52) == 0xf);                /* FAB5_SOC stays */
	CHECK(f.word[idx(&f, 0x2806001f0ull)] == 0x0f0003ff);
	CHECK(pmgr_level(p, 49) == 0xf);               /* FAB0_PIOGW, critical, no PS word */
	pmgr_destroy(p);
}

/* 5. busy mask and the bit-28 leg of the PS-level write */
static void t_busy_bit28(void)
{
	struct fake f; struct tb_ops o; struct pmgr_cfg c; struct pmgr *p;

	fresh(&f); o = OPS(&f); c = CFG(0);
	CHECK(pmgr_create(&o, &c, &p) == TB_OK);
	/* TARGET == want but bit 10 set: must still write (busy mask 0x40000400), then clear bit 10.
	 * Hand: 0x000007ff -> (v & 0xfffffcf0)|f = 0x000004ff. The fake hardware keeps the sticky bits
	 * 9:8 and sets ACTUAL f, so the readback is 0x7ff; step 5 then writes 0x7ff & ~0x400 = 0x3ff. */
	f.word[idx(&f, 0x280600290ull)] = 0x000007ff;
	CHECK(pmgr_set_ps_level(p, 72, 0xf) == TB_OK);
	CHECK(nwrites(&f) == 2);
	CHECK(nth_w(&f, 0)->v == 0x000004ff);           /* (0x7ff & 0xfffffcf0) | f = 0x4f0 | f */
	CHECK(nth_w(&f, 1)->v == 0x000003ff);

	/* bit 28 with TARGET == f: first write v & 0xeffffcff, then the normal write.
	 * v = 0x100000ff: first 0x100000ff & 0xeffffcff = 0x000000ff; normal: (0xff & fffffcf0)|f = 0xff */
	nth_w(&f, 0); f.nev = 0;
	f.word[idx(&f, 0x280600350ull)] = 0x100000ff;
	CHECK(pmgr_set_ps_level(p, 96, 0xf) == TB_OK);
	CHECK(nwrites(&f) == 2);
	CHECK(nth_w(&f, 0)->v == 0x000000ff);
	CHECK(nth_w(&f, 1)->v == 0x000000ff);
	CHECK(f.word[idx(&f, 0x280600350ull)] == 0x000000ff);

	/* bit 28 with TARGET != f: refused, nothing written (macOS panics; we must not) */
	f.nev = 0;
	f.word[idx(&f, 0x280600358ull)] = 0x10000040;
	CHECK(pmgr_set_ps_level(p, 97, 0xf) == TB_ERR_INVAL);
	CHECK(nwrites(&f) == 0);
	pmgr_destroy(p);
}

/* 6. a missed ACTUAL is logged and ignored, with the 8 ms budget */
static void t_timeout(void)
{
	struct fake f; struct tb_ops o; struct pmgr_cfg c; struct pmgr *p; int i, seen = 0;

	fresh(&f); o = OPS(&f); c = CFG(0); f.stuck_actual = 1;
	CHECK(pmgr_create(&o, &c, &p) == TB_OK);
	CHECK(pmgr_acquire(p, 72, PMGR_RUN) == TB_OK);
	CHECK(pmgr_nonfatal_timeouts(p) == 1);
	for (i = 0; i < f.nev; i++)
		if (f.ev[i].t == EV_POLL) { seen++; CHECK(f.ev[i].to == 8000 && f.ev[i].mask == 0xf0 && f.ev[i].v == 0xf0); }
	CHECK(seen == 1);
	pmgr_destroy(p);
}

/* 7. CIO reconfig: acio1 = trigger 0x4, busy 0x8; acio0 = trigger 0x1, busy 0x2 */
static void t_reconfig(void)
{
	struct fake f; struct tb_ops o; struct pmgr_cfg c; struct pmgr *p;

	fresh(&f); o = OPS(&f); c = CFG(0);
	CHECK(pmgr_create(&o, &c, &p) == TB_OK);
	CHECK(pmgr_acquire(p, 602, PMGR_RUN) == TB_OK);
	CHECK(f.nev == 3);
	CHECK(f.ev[0].t == EV_POLL && f.ev[0].a == RECONF && f.ev[0].mask == 0x8 && f.ev[0].v == 0 && f.ev[0].to == 8000);
	CHECK(f.ev[1].t == EV_W && f.ev[1].a == RECONF && f.ev[1].v == 0x4);
	CHECK(f.ev[2].t == EV_POLL && f.ev[2].mask == 0x8 && f.ev[2].v == 0 && f.ev[2].to == 10000000);
	CHECK(pmgr_acquire(p, 602, PMGR_RUN) == TB_OK);  /* second ref: no new edge */
	CHECK(f.nev == 3);
	CHECK(pmgr_release(p, 602, PMGR_RUN) == TB_OK);
	CHECK(pmgr_release(p, 602, PMGR_RUN) == TB_OK);   /* falling edge does nothing */
	CHECK(f.nev == 3);
	CHECK(pmgr_acquire(p, 602, PMGR_RUN) == TB_OK);  /* rising edge again after full release */
	CHECK(f.nev == 6);
	CHECK(pmgr_release(p, 602, PMGR_RUN) == TB_OK);
	f.nev = 0;
	CHECK(pmgr_acquire(p, 601, PMGR_RUN) == TB_OK);
	CHECK(f.ev[0].mask == 0x2 && f.ev[1].v == 0x1);
	CHECK(pmgr_release(p, 601, PMGR_RUN) == TB_OK);
	/* hard timeout: error, refs rolled back */
	f.stuck_busy = 1; f.reconfig_val = 0x8; f.nev = 0;
	CHECK(pmgr_acquire(p, 602, PMGR_RUN) == TB_ERR_TIMEOUT);
	CHECK(pmgr_level(p, 602) == 0);
	f.stuck_busy = 0; f.reconfig_val = 0;
	CHECK(pmgr_acquire(p, 602, PMGR_RUN) == TB_OK); /* refcount was rolled back, so this is a fresh edge */
	pmgr_destroy(p);
}

/* 8. VDD_CIO ordering: pmVC on before a USB_AON, off after the last */
static void t_vdd(void)
{
	struct fake f; struct tb_ops o; struct pmgr_cfg c; struct pmgr *p; int i, k;

	fresh(&f); o = OPS(&f); c = CFG(1);
	CHECK(pmgr_create(&o, &c, &p) == TB_OK);
	CHECK(pmgr_acquire(p, 264, PMGR_RUN) == TB_OK);   /* closure: 56, 263, then 264 */
	CHECK(f.ev[0].t == EV_SMC && f.ev[0].a == 0x706d5643 && f.ev[0].v == 0x101);
	for (i = 0, k = 0; i < f.nev; i++) if (f.ev[i].t == EV_SMC) k++;
	CHECK(k == 1);
	for (i = 0; i < f.nev; i++)
		if (f.ev[i].t == EV_W) { CHECK(i > 0); break; }       /* no PS write before the rail */
	CHECK(pmgr_acquire(p, 261, PMGR_RUN) == TB_OK);   /* second USB_AON: no second pmVC */
	for (i = 0, k = 0; i < f.nev; i++) if (f.ev[i].t == EV_SMC) k++;
	CHECK(k == 1);
	CHECK(pmgr_release(p, 264, PMGR_RUN) == TB_OK);
	for (i = 0, k = 0; i < f.nev; i++) if (f.ev[i].t == EV_SMC) k++;
	CHECK(k == 1);                                    /* rail still needed by ATC0 */
	f.nev = 0;
	CHECK(pmgr_release(p, 261, PMGR_RUN) == TB_OK);
	{ int smc = -1, aon_w = -1; /* off is sent after the last USB_AON PS write (ATC0_USB_AON) */
	  for (i = 0; i < f.nev; i++) {
		if (f.ev[i].t == EV_SMC) { CHECK(smc < 0); smc = i; CHECK(f.ev[i].v == 0x100); }
		if (f.ev[i].t == EV_W && f.ev[i].a == 0x288300148ull) aon_w = i;
	  }
	  CHECK(smc >= 0 && aon_w >= 0 && aon_w < smc); }
	pmgr_destroy(p);

	/* an SMC failure on the way up aborts the acquire with no PS write and no leaked refs */
	fresh(&f); o = OPS(&f); f.smc_fail = 1;
	CHECK(pmgr_create(&o, &c, &p) == TB_OK);
	CHECK(pmgr_acquire(p, 263, PMGR_RUN) == TB_ERR_INVAL);
	CHECK(nwrites(&f) == 0);
	f.smc_fail = 0;
	CHECK(pmgr_acquire(p, 263, PMGR_RUN) == TB_OK);
	pmgr_destroy(p);

	/* feature off (vdd-cio-rail-pg == 0): no SMC traffic; feature on without the op: refused */
	fresh(&f); o = OPS(&f); c = CFG(0);
	CHECK(pmgr_create(&o, &c, &p) == TB_OK);
	CHECK(pmgr_acquire(p, 263, PMGR_RUN) == TB_OK);
	for (i = 0; i < f.nev; i++) CHECK(f.ev[i].t != EV_SMC);
	pmgr_destroy(p);
	o.smc_write32 = NULL; c = CFG(1);
	CHECK(pmgr_create(&o, &c, &p) == TB_ERR_INVAL);
}

/* 9. bad tables are refused */
static void t_table(void)
{
	struct fake f; struct tb_ops o; struct pmgr_cfg c; struct pmgr *p;
	static const struct pmgr_dev bad[] = { { 1, 0, 0, 1, { 2 }, 0x10 } }; /* missing parent */

	fresh(&f); o = OPS(&f);
	c = CFG(0); c.devs = bad; c.ndevs = 1;
	CHECK(pmgr_create(&o, &c, &p) == TB_ERR_INVAL);
}

int main(void)
{
	t_rule(); t_replay(); t_refs(); t_critical(); t_busy_bit28(); t_timeout(); t_reconfig(); t_vdd(); t_table();
	if (fails) { fprintf(stderr, "%d check(s) failed\n", fails); return 1; }
	puts("pmgr_ps ok");
	return 0;
}
