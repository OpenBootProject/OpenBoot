/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* test_tbsvc_dart.c: TB_DART for dart-apciec1 (P2c plan 5.3, P2C-CHECKS): every SID not bound ends at TCR 1 / TTBR 0 (253..255 included), the bound
 * SIDs carry the guest table, S_i2a the doorbell table with its enable bit, the audit refuses a SID that kept its old state, the order is closed
 * first, bound last, a call never exceeds the access budget, a locked or foreign DART is not written, REMOVE closes the bound SIDs, another port's
 * call is refused. Two DARTs behind one registration (tbdart_set: ports 2 and 3) keep their own registers and DART_UP bits; port 1 never has one. */
// TB_SOURCES: tbsvc.c tbsvc_allow.c tbsvc_dart.c tbsvc_allow_t6050.c
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "tbsvc_dart.h"

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)

#define GUEST_TTBR 0x00123401u
#define DOOR_TTBR 0x00077001u

struct fake {
	uint32_t tcr[256], ttbr[256], ens[8], dis[8], prot, p3, tlb;
	unsigned reads, writes, tlb_busy_reads;
	int stuck_sid; /* a stream whose TCR ignores writes (-1: none) */
	/* write log: sid or -1 for a non-stream register, and kind (0 = closing TCR/TTBR, 1 = bind) */
	int first_bind_write, last_close_write, nwr;
	unsigned wr_nonbound_after_bind;
	int bound_started;
	uint32_t owned0;
};

static uint32_t f_rd(void *c, uint32_t off)
{
	struct fake *f = c;

	f->reads++;
	if (off == TBDART_OFF_PROTECT)
		return f->prot;
	if (off == TBDART_OFF_PARAMS3)
		return f->p3;
	if (off == TBDART_OFF_TLBCMD) {
		if (f->tlb_busy_reads) {
			f->tlb_busy_reads--;
			return TBDART_TLB_BUSY;
		}
		return 0;
	}
	if (off >= TBDART_OFF_TCR && off < TBDART_OFF_TCR + 4 * 256)
		return f->tcr[(off - TBDART_OFF_TCR) / 4];
	if (off >= TBDART_OFF_TTBR && off < TBDART_OFF_TTBR + 4 * 256)
		return f->ttbr[(off - TBDART_OFF_TTBR) / 4];
	return 0xdeadbeefu;
}

static int is_bound_sid(unsigned sid) { return sid == 0 || sid == 1 || sid == 2 || sid == 255; }

static void f_wr(void *c, uint32_t off, uint32_t v)
{
	struct fake *f = c;

	f->writes++;
	f->nwr++;
	if (off >= TBDART_OFF_TCR && off < TBDART_OFF_TCR + 4 * 256) {
		unsigned sid = (off - TBDART_OFF_TCR) / 4;

		if ((int)sid != f->stuck_sid)
			f->tcr[sid] = v;
		if (v == TBDART_TCR_TABLE)
			f->bound_started = 1;
		if (!is_bound_sid(sid) && f->bound_started)
			f->wr_nonbound_after_bind++;
	} else if (off >= TBDART_OFF_TTBR && off < TBDART_OFF_TTBR + 4 * 256) {
		unsigned sid = (off - TBDART_OFF_TTBR) / 4;

		f->ttbr[sid] = v;
		if (v && !is_bound_sid(sid))
			f->wr_nonbound_after_bind += 1000; /* a table on a SID that must stay closed */
	} else if (off >= TBDART_OFF_ENSTREAM && off < TBDART_OFF_ENSTREAM + 32) {
		f->ens[(off - TBDART_OFF_ENSTREAM) / 4] |= v;
	} else if (off >= TBDART_OFF_DISSTREAM && off < TBDART_OFF_DISSTREAM + 32) {
		f->dis[(off - TBDART_OFF_DISSTREAM) / 4] |= v;
		f->ens[(off - TBDART_OFF_DISSTREAM) / 4] &= ~v;
	} else if (off == TBDART_OFF_TLBCMD) {
		f->tlb = v;
	} else {
		printf("FAIL: write to unexpected offset 0x%x\n", off);
		fails++;
	}
}

static void fake_reset(struct fake *f)
{
	unsigned i;

	memset(f, 0, sizeof *f);
	f->p3 = 0x2a2a0204u;
	f->stuck_sid = -1;
	for (i = 0; i < 256; i++) { /* a power-up the boot chain did not program, plus some leftovers */
		f->tcr[i] = (i % 7 == 0) ? 0u : (i % 11 == 0) ? 0xbu : 1u;
		f->ttbr[i] = (i % 13 == 0) ? 0x00555501u : 0u;
	}
}

static void mkcfg(struct tbdart_cfg *c)
{
	memset(c, 0, sizeof *c);
	c->port = 2;
	c->ttbr_guest = GUEST_TTBR;
	c->ttbr_door = DOOR_TTBR;
	c->owned[0] = 0x7u;
	c->s_i2a = 255;
	c->isolated = 1;
}

static struct tbsvc s;
static struct tbsvc_dart d;
static struct fake f;
static uint64_t pr[4], rr[4];

static int64_t call(unsigned op, unsigned port)
{
	uint64_t a[4] = {port, op, 0, 0};

	return tbsvc_dispatch(&s, TBSVC_FID(TBSVC_CALL_DART), a, rr);
}

static void setup(void)
{
	struct tbdart_ops ops = {&f, f_rd, f_wr};
	struct tbdart_cfg c;

	fake_reset(&f);
	mkcfg(&c);
	tbsvc_init(&s, 0, &tbsvc_tabs_default, 0);
	CHECK(tbdart_init(&d, &ops, &c) == TBSVC_OK);
	tbsvc_register(&s, TBSVC_CALL_DART, tbdart_handler, &d);
}

/* run INSTALL until it is not PENDING; returns the final status, *calls the number of calls; every call is checked against the budget */
static int64_t install_all(unsigned *calls)
{
	int64_t r;
	unsigned n = 0;

	do {
		unsigned before = f.reads + f.writes;

		r = call(TBDART_OP_INSTALL, 2);
		n++;
		CHECK(f.reads + f.writes - before <= TBDART_CALL_ACCESSES);
	} while (r == TBSVC_PENDING && n < 200);
	*calls = n;
	return r;
}

/* tbdart_set: dart-apciec1 (port 2) and dart-apciec2 (port 3) behind one TB_DART */
static void t_two_darts(void)
{
	static struct fake f3;
	static struct tbsvc_dart d3;
	struct tbdart_set set;
	struct tbdart_cfg c;
	int64_t r;
	unsigned n = 0, before;

	setup();
	fake_reset(&f3);
	mkcfg(&c);
	c.port = 3;
	CHECK(tbdart_init(&d3, &(struct tbdart_ops){&f3, f_rd, f_wr}, &c) == TBSVC_OK);
	memset(&set, 0, sizeof set);
	set.dart[2] = &d;
	set.dart[3] = &d3;
	tbsvc_register(&s, TBSVC_CALL_DART, tbdart_set_handler, &set);
	do {
		r = call(TBDART_OP_INSTALL, 3);
		n++;
	} while (r == TBSVC_PENDING && n < 200);
	CHECK(r == TBSVC_OK && d3.phase == TBDART_UP && d.phase == TBDART_IDLE);
	CHECK((s.state[3] & TBSVC_PRE_DART_UP) && !(s.state[2] & TBSVC_PRE_DART_UP));
	CHECK(f.reads + f.writes == 0 && f3.ttbr[255] == DOOR_TTBR && f3.ttbr[1] == GUEST_TTBR);
	/* port 3 REMOVE clears only port 3's bit */
	s.state[2] |= TBSVC_PRE_DART_UP;
	n = 0;
	do {
		r = call(TBDART_OP_REMOVE, 3);
		n++;
	} while (r == TBSVC_PENDING && n < 200);
	CHECK(r == TBSVC_OK && !(s.state[3] & TBSVC_PRE_DART_UP) && (s.state[2] & TBSVC_PRE_DART_UP) && f.reads + f.writes == 0);
	/* a port without a DART in the set, port 1 */
	set.dart[3] = NULL;
	before = f3.reads + f3.writes;
	CHECK(call(TBDART_OP_QUERY, 3) == TBSVC_E_DENIED && f3.reads + f3.writes == before);
	CHECK(call(TBDART_OP_QUERY, 1) == TBSVC_E_PORT1);
	/* the port of a DART: 2 or 3 only */
	c.port = 1;
	CHECK(tbdart_init(&d3, &(struct tbdart_ops){&f3, f_rd, f_wr}, &c) == TBSVC_E_INVAL);
	c.port = 4;
	CHECK(tbdart_init(&d3, &(struct tbdart_ops){&f3, f_rd, f_wr}, &c) == TBSVC_E_INVAL);
}

int main(void)
{
	unsigned calls, i;
	int64_t r;
	struct tbdart_cfg c;
	struct tbdart_ops ops = {&f, f_rd, f_wr};
	uint32_t bind[8];

	(void)pr;
	CHECK(TBSVC_FID(TBSVC_CALL_DART) == 0xC6000104u);
	t_two_darts();

	/* init refusals */
	fake_reset(&f);
	mkcfg(&c);
	c.ttbr_guest = 0x1000;
	CHECK(tbdart_init(&d, &ops, &c) == TBSVC_E_INVAL);
	mkcfg(&c);
	c.ttbr_door = c.ttbr_guest;
	CHECK(tbdart_init(&d, &ops, &c) == TBSVC_E_INVAL);
	mkcfg(&c);
	c.s_i2a = 256;
	CHECK(tbdart_init(&d, &ops, &c) == TBSVC_E_INVAL);
	mkcfg(&c);
	c.owned[0] = 0;
	CHECK(tbdart_init(&d, &ops, &c) == TBSVC_E_INVAL);
	mkcfg(&c);
	c.owned[7] = 0x80000000u; /* SID 255 carries the guest table: the doorbell stream is never bound to it */
	CHECK(tbdart_init(&d, &ops, &c) == TBSVC_E_INVAL);

	/* bindable bitmap: no SID 0, no S_i2a */
	mkcfg(&c);
	c.owned[7] = 0;
	tbdart_bindable(&c, bind);
	CHECK(bind[0] == 0x6u && bind[7] == 0);

	/* not isolated: refused, nothing read or written */
	setup();
	d.cfg.isolated = 0;
	CHECK(call(TBDART_OP_INSTALL, 2) == TBSVC_E_PRECOND);
	CHECK(f.reads == 0 && f.writes == 0);

	/* locked and foreign layout: nothing written */
	setup();
	f.prot = 1;
	CHECK(call(TBDART_OP_INSTALL, 2) == TBSVC_E_HW && f.writes == 0);
	setup();
	f.p3 = 0x2a2a0300u;
	CHECK(call(TBDART_OP_INSTALL, 2) == TBSVC_E_HW && f.writes == 0);

	/* the full install */
	setup();
	r = install_all(&calls);
	CHECK(r == TBSVC_OK);
	CHECK(calls >= 26 && calls <= 40); /* 506 sweep + 16 bind + 512 audit accesses at <= 40 per call */
	CHECK(rr[1] & TBDART_F_AUDITED);
	CHECK(d.phase == TBDART_UP);
	CHECK(tbsvc_state_get(&s, 2) & TBSVC_PRE_DART_UP);
	CHECK(f.wr_nonbound_after_bind == 0); /* closed first, bound last */
	for (i = 0; i < 256; i++) {
		if (i == 255) {
			CHECK(f.tcr[i] == TBDART_TCR_TABLE && f.ttbr[i] == DOOR_TTBR);
		} else if (i <= 2) {
			CHECK(f.tcr[i] == TBDART_TCR_TABLE && f.ttbr[i] == GUEST_TTBR);
		} else {
			CHECK(f.tcr[i] == TBDART_TCR_CLOSED && f.ttbr[i] == 0); /* 253, 254 included */
		}
	}
	CHECK((f.ens[0] & 7u) == 7u && (f.ens[7] & 0x80000000u));
	CHECK(f.ens[1] == 0 && f.ens[6] == 0); /* no other stream enabled */
	CHECK(d.call_max <= TBDART_CALL_ACCESSES);
	/* a second INSTALL while up costs nothing */
	{
		unsigned a0 = f.reads + f.writes;

		CHECK(call(TBDART_OP_INSTALL, 2) == TBSVC_OK && f.reads + f.writes == a0);
	}
	/* STATUS: one read at most, flush busy shows as pending without waiting */
	f.tlb_busy_reads = 1;
	{
		unsigned a0 = f.reads;

		CHECK(call(TBDART_OP_STATUS, 2) == TBSVC_OK && f.reads - a0 == 1);
		CHECK(rr[1] & TBDART_F_FLUSH_PENDING && rr[1] & TBDART_F_AUDITED);
		CHECK(call(TBDART_OP_STATUS, 2) == TBSVC_OK && !(rr[1] & TBDART_F_FLUSH_PENDING));
	}
	CHECK(call(TBDART_OP_QUERY, 2) == TBSVC_OK && (rr[1] & TBDART_CAP_APCIEC1) && rr[2] == TBDART_UP);

	/* REMOVE: the bound SIDs close, the state bit drops at the first call, other SIDs are not written */
	{
		unsigned calls2 = 0, w0 = f.writes;
		int64_t q;

		do {
			q = call(TBDART_OP_REMOVE, 2);
			CHECK(!(tbsvc_state_get(&s, 2) & TBSVC_PRE_DART_UP));
			calls2++;
		} while (q == TBSVC_PENDING && calls2 < 20);
		CHECK(q == TBSVC_OK && d.phase == TBDART_IDLE);
		CHECK(f.writes - w0 == 16); /* 4 bound SIDs x (TCR, TTBR, disable, flush) */
		for (i = 0; i < 256; i++)
			CHECK(f.tcr[i] == TBDART_TCR_CLOSED && f.ttbr[i] == 0);
		CHECK(f.ens[0] == 0 && f.ens[7] == 0);
		CHECK(call(TBDART_OP_REMOVE, 2) == TBSVC_OK); /* nothing installed: no-op */
	}
	/* install again after a remove */
	r = install_all(&calls);
	CHECK(r == TBSVC_OK && (tbsvc_state_get(&s, 2) & TBSVC_PRE_DART_UP));

	/* the audit refuses a stream that kept its state */
	setup();
	f.stuck_sid = 77;
	f.tcr[77] = 0; /* TCR 0 = bypass and the write does not take */
	r = install_all(&calls);
	CHECK(r == TBSVC_E_HW && d.phase == TBDART_FAILED);
	CHECK(!(tbsvc_state_get(&s, 2) & TBSVC_PRE_DART_UP));
	/* REMOVE is the way out of FAILED, and a new INSTALL starts again */
	f.stuck_sid = -1;
	CHECK(call(TBDART_OP_REMOVE, 2) == TBSVC_PENDING || d.phase == TBDART_IDLE);
	while (call(TBDART_OP_REMOVE, 2) == TBSVC_PENDING)
		;
	r = install_all(&calls);
	CHECK(r == TBSVC_OK);

	/* an interrupted install is safe: REMOVE in the middle, then a full install */
	setup();
	CHECK(call(TBDART_OP_INSTALL, 2) == TBSVC_PENDING);
	CHECK(call(TBDART_OP_INSTALL, 2) == TBSVC_PENDING);
	while (call(TBDART_OP_REMOVE, 2) == TBSVC_PENDING)
		;
	CHECK(d.phase == TBDART_IDLE);
	r = install_all(&calls);
	CHECK(r == TBSVC_OK);

	/* port 3 and port 1 and a bad op never touch the DART */
	setup();
	CHECK(call(TBDART_OP_INSTALL, 3) == TBSVC_E_DENIED && f.reads + f.writes == 0);
	CHECK(call(TBDART_OP_INSTALL, 1) == TBSVC_E_PORT1 && f.reads + f.writes == 0);
	CHECK(call(9, 2) == TBSVC_E_INVAL && f.reads + f.writes == 0);
	/* a handler-less port is NOSYS */
	{
		struct tbsvc s2;
		uint64_t a[4] = {2, 1, 0, 0};

		tbsvc_init(&s2, 0, &tbsvc_tabs_default, 0);
		CHECK(tbsvc_dispatch(&s2, TBSVC_FID(TBSVC_CALL_DART), a, rr) == TBSVC_E_NOSYS);
	}
	/* the handler source has no print, wait or global */
	{
		FILE *fp = fopen("../../openboot/src/tbsvc/tbsvc_dart.c", "r");
		char buf[32768];
		size_t n;

		CHECK(fp != 0);
		if (fp) {
			n = fread(buf, 1, sizeof buf - 1, fp);
			buf[n] = 0;
			fclose(fp);
			CHECK(!strstr(buf, "printf") && !strstr(buf, "delay") && !strstr(buf, "while (!") && !strstr(buf, "sleep"));
		}
	}
	if (fails)
		return 1;
	printf("test_tbsvc_dart: ok\n");
	return 0;
}
