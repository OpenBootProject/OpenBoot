/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
// TB_SOURCES: dp_seq.c tbdp_allow_t6050.c tbsvc_allow.c tbsvc_allow_t6050.c
/* dp_seq.c's dpin / dpxbar sequences of XDR A (atc1-dpin0 -> dispext0 core 0) driven through the DP video allow-list, the way
 * tbmon_dp.c binds them (plan tb5-dp v2 section 5.3): with TBSVC_PRE_TUNNEL set before the acquire no access is refused; the bit
 * cleared after the release at count 0 refuses any later dpin access; the DFP1 bring-up never writes dpxbar 0x40 (MUX1). */
#include <stdio.h>
#include <string.h>
#include "dp_seq.h"
#include "tbdp_allow.h"

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)
#define CHECKEQ(a, b) do { unsigned long long a_ = (a), b_ = (b); if (a_ != b_) { printf("FAIL line %d: %s = 0x%llx, want 0x%llx\n", __LINE__, #a, a_, b_); fails++; } } while (0)

#define XB 0x2ab24c000ull
#define DP0 0x2a9e50000ull

static struct {
	uint64_t a[64]; uint32_t v[64]; int n;
	int refused, writes40, accesses;
	uint16_t st[TBSVC_NPORTS + 1];
} F;
static int slot(uint64_t a)
{
	int i;
	for (i = 0; i < F.n; i++) if (F.a[i] == a) return i;
	F.a[F.n] = a; F.v[F.n] = 0; return F.n++;
}
static int ok(uint64_t a, unsigned acc)
{
	F.accesses++;
	if (tbdp_access_check(F.st, a, 4, acc, NULL) != TBSVC_OK) {
		F.refused++;
		return 0;
	}
	return 1;
}
static uint32_t f_rd(void *c, uint64_t a) { (void)c; return ok(a, TBSVC_ACC_R) ? F.v[slot(a)] : 0xffffffffu; }
static void f_wr(void *c, uint64_t a, uint32_t v)
{
	(void)c;
	if (a == XB + 0x40) F.writes40++;
	if (!ok(a, TBSVC_ACC_W)) return;
	F.v[slot(a)] = v;
	if (a == DP0 + 0x0c) F.v[slot(DP0 + 0x10)] = v & 1; /* the ACK follows */
}
static int f_poll(void *c, uint64_t a, uint32_t m, uint32_t w, uint32_t us)
{
	(void)c; (void)us;
	if (!ok(a, TBSVC_ACC_R)) return TB_ERR_TIMEOUT;
	return (F.v[slot(a)] & m) == w ? TB_OK : TB_ERR_TIMEOUT;
}
static void f_delay(void *c, uint32_t us) { (void)c; (void)us; }
static int h_start(void *c) { (void)c; return 0; }
static int h_open(void *c, unsigned o) { (void)c; CHECKEQ(o, 1); return 0; }
static void h_stop(void *c) { (void)c; }
static void h_close(void *c) { (void)c; }

int main(void)
{
	static const struct tb_ops ops = {.read32 = f_rd, .write32 = f_wr, .poll32 = f_poll, .delay_us = f_delay};
	static const struct tb_dpin_hooks hk = {NULL, h_start, h_open, h_stop, h_close};
	struct tb_dpin d;
	struct tb_dpxbar x;

	F.v[slot(DP0)] = TB_DPIN_HPD_LEVEL;
	CHECKEQ(tb_dpin_init(&d, &ops, &hk, DP0, 1, 0), TB_OK);
	CHECKEQ(tb_dpxbar_init(&x, &ops, XB, 1), TB_OK);

	/* ATC_PS + TUNNEL (set before the acquire): the whole XDR A cycle, nothing refused */
	F.st[2] = TBSVC_PRE_ATC_PS | TBSVC_PRE_TUNNEL;
	CHECKEQ(tb_dpin_tunnel_acquire(&d), TB_OK);        /* count 1 (S9) */
	CHECKEQ(tb_dpin_tunnel_acquire(&d), TB_OK);        /* count 2 (Activate) */
	CHECKEQ(tb_dpxbar_connect(&x, &d, 0, 0), TB_OK);
	CHECKEQ(tb_dpin_make_active(&d, 1), TB_OK);
	tb_dpxbar_pclk_ready(&x, 1, 1);
	CHECKEQ(tb_dpxbar_take_down(&x, &d, 0, 0), TB_OK); /* WillChange */
	CHECKEQ(tb_dpxbar_bring_up(&x, &d, 0, 0, 0x1e), TB_OK); /* DidChange */
	CHECKEQ(tb_dpin_make_active(&d, 0), TB_OK);         /* Deactivate */
	CHECKEQ(tb_dpxbar_take_down(&x, &d, 0, 0), TB_OK);
	CHECKEQ(tb_dpin_tunnel_release(&d), TB_OK);         /* count 1 */
	CHECKEQ(tb_dpin_tunnel_release(&d), TB_OK);         /* count 0: 0x08 clear while the bit is still set */
	CHECKEQ(F.refused, 0);
	CHECKEQ(F.writes40, 0);
	CHECKEQ(F.v[slot(DP0 + 0x08)] & 3, 0);
	/* the 0x44 mux after connect: DFP1 nibbles [15:12] and [3:0] = mux 0 */
	CHECKEQ(F.v[slot(XB + 0x44)] & 0xf00f, 0);

	/* the bit cleared after the release at count 0: any later dpin access is refused by the table */
	F.st[2] = TBSVC_PRE_ATC_PS;
	F.refused = 0;
	F.accesses = 0;
	CHECKEQ(tb_dpin_make_active(&d, 1), TB_DP_ERR_NOTUNNEL); /* dp_seq's own gate first: no access at all */
	CHECKEQ(F.accesses, 0);
	d.tunnel_use = 1; /* a stale count: the table still refuses */
	tb_dpin_make_active(&d, 1);
	CHECK(F.refused > 0);
	F.refused = 0;
	tb_dpxbar_connect(&x, &d, 0, 0);
	CHECK(F.refused > 0); /* dpxbar writes need ATC_PS + TUNNEL */

	if (fails)
		printf("test_dp_seq_allow: %d failures\n", fails);
	return fails != 0;
}
