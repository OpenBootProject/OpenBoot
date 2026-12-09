/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
// TB_SOURCES: usb_ss_pipe.c
/* Host test of usb_ss_pipe.c (pipehandler dummy <-> USB3) with a fake MMIO. The expected values are written by hand from the
 * reference order (private RE tb5-wave6/C-usb-ss.md section 4; BIST pulse register re-read in the 27.3 kernelcache: CFG2 +0x08 bit 5);
 * they are not produced by the code under test. */
#include <stdio.h>
#include <string.h>
#include "usb_ss_pipe.h"

#define PH 0x382a84000ull
#define CFG 0x382200000ull
#define BI 0x383000000ull /* any base: row 35 */

#define MAXEV 256
struct ev { int w; uint64_t a; uint32_t v; };
static struct {
	struct ev ev[MAXEV]; int nev;
	uint32_t ph[16], cfg28, bist[0x120 / 4];
	int no_ack, bist_reads;
} F;

static uint32_t *reg(uint64_t a)
{
	if (a >= PH && a < PH + 0x40) return &F.ph[(a - PH) / 4];
	if (a == CFG + 0x28) return &F.cfg28;
	if (a >= BI && a < BI + 0x120) return &F.bist[(a - BI) / 4];
	return NULL;
}
static uint32_t f_read(void *c, uint64_t a)
{
	uint32_t *r = reg(a);
	(void)c;
	if (a >= BI && a < BI + 0x120) F.bist_reads++;
	if (a == PH + 0x14) return F.no_ack ? 0 : F.ph[0x10 / 4] & 1u; /* ack follows the request */
	if (a == CFG + 0x28) return (F.ph[0x0c / 4] & 0x73u) == 0x10u ? F.cfg28 | (1u << 30) : F.cfg28 & ~(1u << 30);
	if (a == BI + 0x104) return 0x40u; /* BIST: done, not busy */
	return r ? *r : 0xdeadbeefu;
}
static void f_write(void *c, uint64_t a, uint32_t v)
{
	uint32_t *r = reg(a);
	(void)c;
	if (F.nev < MAXEV) { F.ev[F.nev].w = 1; F.ev[F.nev].a = a; F.ev[F.nev].v = v; F.nev++; }
	if (r) *r = v;
}
static int f_poll(void *c, uint64_t a, uint32_t m, uint32_t w, uint32_t t)
{
	(void)t;
	return (f_read(c, a) & m) == w ? TB_OK : TB_ERR_TIMEOUT;
}
static void f_delay(void *c, uint32_t us) { (void)c; (void)us; }

static const struct tb_ops ops = { .read32 = f_read, .write32 = f_write, .poll32 = f_poll, .delay_us = f_delay };
static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); fails++; } } while (0)

static void reset(uint32_t aon)
{
	memset(&F, 0, sizeof F);
	F.ph[0x04 / 4] = 0x16;   /* OVERRIDE_VAL as read on the M5 (drd1) */
	F.ph[0x0c / 4] = 0x22;   /* the boot-time Asahi dummy */
	F.ph[0x1c / 4] = aon;
	F.ph[0x20 / 4] = 0x9332; /* the boot-time Asahi NON_SELECTED */
	F.cfg28 = 0x8f660003u;
}
/* index of the first write to a, at or after from; -1 = none */
static int wix(uint64_t a, int from)
{
	int i;
	for (i = from < 0 ? 0 : from; i < F.nev; i++) if (F.ev[i].a == a) return i;
	return -1;
}
/* index of the first write to a whose value has (v & m) == want */
static int wixv(uint64_t a, uint32_t m, uint32_t want, int from)
{
	int i;
	for (i = from < 0 ? 0 : from; i < F.nev; i++) if (F.ev[i].a == a && (F.ev[i].v & m) == want) return i;
	return -1;
}

int main(void)
{
	struct usb_ss_pipe p = { &ops, PH, CFG, 0 };
	struct usb_ss_pipe_res r;
	int i_req, i_ns, i_mclk, i_mode, i_rel, i_ovr, n, i;

	/* controller in reset: refused, nothing written */
	reset(0);
	CHECK(usb_ss_pipe_to_usb3(&p, &r) == TB_ERR_INVAL);
	CHECK(F.nev == 0);
	CHECK(usb_ss_pipe_to_dummy(&p, &r) == TB_ERR_INVAL);
	CHECK(F.nev == 0);

	/* dummy -> USB3 without BIST */
	reset(1);
	CHECK(usb_ss_pipe_to_usb3(&p, &r) == TB_OK);
	CHECK(F.ph[0x0c / 4] == 0x10u);
	CHECK(F.ph[0x20 / 4] == 0x8333u); /* 0x9332: NPD 3, NATIVE_RESET 0, other bits kept */
	CHECK(F.ph[0x04 / 4] == 0x10u);   /* RXDETECT override values 0 */
	CHECK((F.ph[0x00 / 4] & 5u) == 0); /* overrides off at the end */
	CHECK(F.ph[0x10 / 4] == 0);        /* lock released */
	CHECK(r.ready == 1 && r.lock_to == 0 && r.ns_to == 0 && r.unlock_to == 0 && r.mux == 0x10u && (r.cfg28 >> 30 & 1));
	CHECK(F.bist_reads == 0 && wix(BI + 0x04, 0) < 0);
	i_ovr = wixv(PH + 0x00, 1, 1, 0);
	i_req = wixv(PH + 0x10, 1, 1, 0);
	i_ns = wix(PH + 0x20, 0);
	i_mclk = wixv(PH + 0x0c, 0x73, 0x02, 0);   /* clock cleared, mode still 2 */
	i_mode = wixv(PH + 0x0c, 0x73, 0x00, 0);   /* mode 0, clock off */
	i_rel = wixv(PH + 0x10, 1, 0, i_req + 1);
	CHECK(wix(PH + 0x04, 0) < i_ovr && i_ovr < i_req && i_req < i_ns && i_ns < i_mclk && i_mclk < i_mode);
	CHECK(wixv(PH + 0x0c, 0x73, 0x10, 0) > i_mode);
	CHECK(i_rel > wixv(PH + 0x0c, 0x73, 0x10, 0));

	/* with the BIST override: on between the lock and NON_SELECTED, off before the mux; two CFG2 bit-5 pulses; CFG1 bit 0 cleared at the end */
	reset(1);
	p.bist = BI;
	CHECK(usb_ss_pipe_to_usb3(&p, &r) == TB_OK);
	CHECK(r.bist_to == 0);
	CHECK(wix(BI + 0x04, 0) > wixv(PH + 0x10, 1, 1, 0));
	CHECK(wix(BI + 0x04, 0) < wix(PH + 0x20, 0));
	for (n = 0, i = 0; (i = wixv(BI + 0x08, 0x20, 0x20, i)) >= 0; i++) n++;
	CHECK(n == 2);
	CHECK((F.bist[0x10c / 4] & 0x1e000000u) == 0x06000000u && (F.bist[0x10c / 4] & 0x00100000u));
	CHECK((F.bist[0x110 / 4] & 0x660u) == 0);
	CHECK((F.bist[0x04 / 4] & 1u) == 0);
	CHECK(wixv(BI + 0x04, 1, 0, wix(PH + 0x20, 0)) < wixv(PH + 0x0c, 0x73, 0x02, 0)); /* BIST off before the mux moves */
	CHECK(F.ph[0x0c / 4] == 0x10u);

	/* lock ack never comes: recorded, the switch is still done (the reference only logs it) */
	reset(1);
	p.bist = 0;
	F.no_ack = 1;
	CHECK(usb_ss_pipe_to_usb3(&p, &r) == TB_OK);
	CHECK(r.lock_to == 1 && r.unlock_to == 0 && F.ph[0x0c / 4] == 0x10u);

	/* back to the dummy */
	reset(1);
	F.ph[0x0c / 4] = 0x10;
	F.ph[0x20 / 4] = 0x8333;
	CHECK(usb_ss_pipe_to_dummy(&p, &r) == TB_OK);
	CHECK(F.ph[0x0c / 4] == 0x42u && r.mux == 0x42u);
	CHECK(F.ph[0x20 / 4] == 0x9332u); /* NPD 2 | NATIVE_RESET on 0x8333 */
	CHECK(F.ph[0x10 / 4] == 0 && (F.ph[0x00 / 4] & 5u) == 0);
	CHECK(wix(PH + 0x20, 0) > wixv(PH + 0x10, 1, 0, wixv(PH + 0x10, 1, 1, 0) + 1)); /* NON_SELECTED after the unlock */

	if (fails) { printf("test_usb_ss_pipe: %d failure(s)\n", fails); return 1; }
	printf("test_usb_ss_pipe: ok\n");
	return 0;
}
