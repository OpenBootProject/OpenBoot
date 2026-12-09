/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
// TB_SOURCES: hpm_mediator.c hpm_decode.c
/* hpm_mediator tests. Expected values are derived by hand from the observed behaviour of the reference system, never from the code under test. The fake bus is a
 * register file with hardware-like semantics: reg 0x14 latches event bits; a write to 0x18 clears
 * the bits written as 1 (write-1-to-clear: INFERRED from "write back the same bytes"). */
#include <stdio.h>
#include <string.h>
#include "hpm_mediator.h"
#include "hpm_decode.h"

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)

struct fake {
	uint8_t reg[4][256][16];
	unsigned reads, writes, touched_port1;
	int fail_read_reg, fail_write_reg; /* -1 = none */
	int inject_after_read14;           /* bit mask to latch right after the next 0x14 read, 0 = none */
	unsigned last_write_len;
	uint8_t last_write[16];
	uint8_t wlog_reg[32]; unsigned wlog_n;
};

static int f_read(void *c, unsigned port, uint8_t reg, uint8_t *buf, unsigned len)
{
	struct fake *f = c;
	f->reads++;
	if (port == 1) f->touched_port1++;
	if (f->fail_read_reg == reg) return TB_ERR_TIMEOUT;
	memcpy(buf, f->reg[port][reg], len);
	if (reg == 0x14 && f->inject_after_read14) {
		f->reg[port][0x14][f->inject_after_read14 >> 8 & 1 ? 1 : 0] |= (uint8_t)f->inject_after_read14;
		f->inject_after_read14 = 0;
	}
	return TB_OK;
}

static int f_write(void *c, unsigned port, uint8_t reg, const uint8_t *buf, unsigned len)
{
	struct fake *f = c;
	unsigned i;
	f->writes++;
	if (port == 1) f->touched_port1++;
	if (f->fail_write_reg == reg) return TB_ERR_TIMEOUT;
	if (f->wlog_n < sizeof f->wlog_reg) f->wlog_reg[f->wlog_n++] = reg;
	f->last_write_len = len;
	memcpy(f->last_write, buf, len);
	if (reg == 0x18) {
		for (i = 0; i < len; i++) f->reg[port][0x14][i] &= (uint8_t)~buf[i];
	} else {
		memcpy(f->reg[port][reg], buf, len);
	}
	return TB_OK;
}

static void fake_init(struct fake *f)
{
	memset(f, 0, sizeof *f);
	f->fail_read_reg = f->fail_write_reg = -1;
}

static struct hpm_med_bus bus_of(struct fake *f)
{
	struct hpm_med_bus b = { f, f_read, f_write };
	return b;
}

static void test_hpm0_refused(void)
{
	struct fake f; struct hpm_med m; struct hpm_med_bus b; struct hpm_med_event ev;
	uint8_t buf[16]; unsigned i, p;
	static const unsigned bad[] = { 0, 1, 4, 255 };
	fake_init(&f); b = bus_of(&f); hpm_med_init(&m, &b);
	/* port 1 = hpm0 (debug link); 0 and 4 are not TB ports */
	for (i = 0; i < sizeof bad / sizeof bad[0]; i++) {
		p = bad[i];
		CHECK(hpm_med_port_ok(p) == 0);
		CHECK(hpm_med_enable(&m, p) == HPM_MED_ERR_REFUSED);
		CHECK(hpm_med_disable(&m, p) == HPM_MED_ERR_REFUSED);
		CHECK(hpm_med_irq(&m, p) == HPM_MED_ERR_REFUSED);
		CHECK(hpm_med_get(&m, p, &ev) == HPM_MED_ERR_REFUSED);
		CHECK(hpm_med_ack(&m, p, 1) == HPM_MED_ERR_REFUSED);
		CHECK(hpm_med_read(&m, p, 0x1a, buf, 4) == HPM_MED_ERR_REFUSED);
		CHECK(hpm_med_cmd_allowed(p, 0x53535053u) == 0);
		CHECK(hpm_med_pending(&m, p) == 0);
	}
	CHECK(hpm_med_port_ok(2) && hpm_med_port_ok(3));
	CHECK(f.reads == 0 && f.writes == 0 && f.touched_port1 == 0); /* the bus was never touched */
}

static void test_mask(void)
{
	struct fake f; struct hpm_med m; struct hpm_med_bus b; unsigned i;
	/* hand-derived from: OR b0 0x07, b1 0x0d, b2 0x08, b4 0x03, b6 0xc0, b7 0x21, b9 0x0b */
	static const uint8_t want0[11] = { 0x07, 0x0d, 0x08, 0, 0x03, 0, 0xc0, 0x21, 0, 0x0b, 0 };
	/* start 0xff everywhere: ORs keep 0xff; byte 7 first loses bits 0,1,3 then gains 0x21 -> 0xf5 */
	static const uint8_t wantff[11] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xf5, 0xff, 0xff, 0xff };
	fake_init(&f); b = bus_of(&f); hpm_med_init(&m, &b);
	CHECK(hpm_med_enable(&m, 2) == TB_OK);
	CHECK(f.last_write_len == 11 && memcmp(f.last_write, want0, 11) == 0);
	CHECK(hpm_med_enable(&m, 2) == TB_OK && f.writes == 1); /* idempotent */
	CHECK(hpm_med_disable(&m, 2) == TB_OK);
	for (i = 0; i < 11; i++) CHECK(f.reg[2][0x16][i] == 0); /* exit path restores the found mask */
	memset(f.reg[3][0x16], 0xff, 11);
	CHECK(hpm_med_enable(&m, 3) == TB_OK);
	CHECK(memcmp(f.last_write, wantff, 11) == 0);
	CHECK(hpm_med_disable(&m, 3) == TB_OK);
	for (i = 0; i < 11; i++) CHECK(f.reg[3][0x16][i] == 0xff);
	/* irq on a disabled port is a state error and touches nothing */
	f.reads = 0;
	CHECK(hpm_med_irq(&m, 3) == HPM_MED_ERR_STATE && f.reads == 0);
}

static void set_state(struct fake *f, unsigned port, uint32_t status, uint32_t data)
{
	unsigned i;
	for (i = 0; i < 4; i++) {
		f->reg[port][0x1a][i] = (uint8_t)(status >> (8 * i));
		f->reg[port][0x5f][i] = (uint8_t)(data >> (8 * i));
	}
}

static void test_no_loss(void)
{
	struct fake f; struct hpm_med m; struct hpm_med_bus b; struct hpm_med_event ev;
	unsigned i; uint32_t last;
	fake_init(&f); b = bus_of(&f); hpm_med_init(&m, &b);
	CHECK(hpm_med_enable(&m, 2) == TB_OK);

	/* idle: spurious interrupt = one read of 0x14, no write, nothing queued (no polling cost) */
	f.reads = f.writes = 0;
	CHECK(hpm_med_irq(&m, 2) == 0 && f.reads == 1 && f.writes == 0 && hpm_med_pending(&m, 2) == 0);
	CHECK(hpm_med_get(&m, 2, &ev) == HPM_MED_ERR_EMPTY);

	/* one event costs exactly four register operations in the macOS order: R14, W18, R1a, R5f */
	f.reg[2][0x14][0] = 0x02; /* plug */
	set_state(&f, 2, 0x1000b21du, 0x98800093u);
	f.reads = f.writes = 0; f.wlog_n = 0;
	CHECK(hpm_med_irq(&m, 2) == 1);
	CHECK(f.reads == 3 && f.writes == 1 && f.wlog_n == 1 && f.wlog_reg[0] == 0x18);
	CHECK(f.reg[2][0x14][0] == 0); /* cleared by writing back the bytes read */
	CHECK(hpm_med_get(&m, 2, &ev) == TB_OK && ev.seq == 1 && ev.plug_count == 1);
	CHECK(ev.int_raw[0] == 0x02);
	/* get does not consume; get and ack cost no register traffic */
	f.reads = f.writes = 0;
	CHECK(hpm_med_get(&m, 2, &ev) == TB_OK && ev.seq == 1 && hpm_med_pending(&m, 2) == 1);

	/* event arriving between the read of 0x14 and the clear (status-update bit 8 -> byte 1 bit 0).
	 * Not part of the bytes we wrote back, so it stays pending and re-raises the line. */
	f.inject_after_read14 = 0x100 | 0x01;
	f.reg[2][0x14][0] = 0x02;
	CHECK(hpm_med_irq(&m, 2) == 1);
	CHECK(f.reg[2][0x14][1] == 0x01 && f.reg[2][0x14][0] == 0); /* new bit survived the clear */
	CHECK(hpm_med_irq(&m, 2) == 1); /* the re-raised line is serviced: event not lost */
	CHECK(hpm_med_pending(&m, 2) == 3 && hpm_med_plug_count(&m, 2) == 2);

	/* ack frees slots in order; an event that arrives after the ack is kept */
	CHECK(hpm_med_ack(&m, 2, 1) == TB_OK && hpm_med_pending(&m, 2) == 2);
	f.reg[2][0x14][0] = 0x02;
	CHECK(hpm_med_irq(&m, 2) == 1 && hpm_med_pending(&m, 2) == 3);
	CHECK(hpm_med_ack(&m, 2, 1) == TB_OK && hpm_med_pending(&m, 2) == 3); /* double ack: no-op */
	CHECK(hpm_med_ack(&m, 2, 99) == TB_ERR_INVAL);
	CHECK(hpm_med_get(&m, 2, &ev) == TB_OK && ev.seq == 2);
	CHECK(hpm_med_ack(&m, 2, 4) == TB_OK && hpm_med_pending(&m, 2) == 0);
	CHECK(hpm_med_plug_count(&m, 2) == 3);

	/* overflow: 30 plug events with no consumer. Visible queue holds 8, the rest coalesce into the
	 * overflow slot; plug count is exact; after ack the merged event is delivered, never dropped. */
	for (i = 0; i < 30; i++) {
		f.reg[2][0x14][0] = 0x02;
		if (i == 29) { f.reg[2][0x14][1] = 0x04; set_state(&f, 2, 0x1000b21du, 0x90000093u); }
		CHECK(hpm_med_irq(&m, 2) == 1);
	}
	CHECK(hpm_med_pending(&m, 2) == HPM_MED_QDEPTH + 1);
	CHECK(hpm_med_plug_count(&m, 2) == 33);
	CHECK(hpm_med_get(&m, 2, &ev) == TB_OK && ev.seq == 5 && !(ev.flags & HPM_EV_F_COALESCED));
	last = 0;
	CHECK(hpm_med_ack(&m, 2, ev.seq + 7) == TB_OK); /* frees all 8 visible, promotes overflow */
	CHECK(hpm_med_pending(&m, 2) == 1);
	CHECK(hpm_med_get(&m, 2, &ev) == TB_OK);
	last = ev.plug_count;
	CHECK(last == 33);
	CHECK(ev.flags & HPM_EV_F_COALESCED);
	CHECK(ev.int_raw[0] == 0x02 && ev.int_raw[1] == 0x04); /* OR of everything merged */
	CHECK(ev.data_raw == 0x90000093u); /* newest state wins */
	CHECK(hpm_med_ack(&m, 2, ev.seq) == TB_OK && hpm_med_pending(&m, 2) == 0);
	CHECK(hpm_med_get(&m, 2, &ev) == HPM_MED_ERR_EMPTY);
	/* ports are independent */
	CHECK(hpm_med_pending(&m, 3) == 0 && hpm_med_plug_count(&m, 3) == 0);
}

static void test_failures(void)
{
	struct fake f; struct hpm_med m; struct hpm_med_bus b; struct hpm_med_event ev;
	fake_init(&f); b = bus_of(&f); hpm_med_init(&m, &b);
	CHECK(hpm_med_enable(&m, 3) == TB_OK);
	set_state(&f, 3, 0x1000b21du, 0x98800093u);
	/* clear fails: nothing queued, count unchanged, bits still pending so the next irq retries */
	f.reg[3][0x14][0] = 0x02;
	f.fail_write_reg = 0x18;
	CHECK(hpm_med_irq(&m, 3) == HPM_MED_ERR_BUS);
	CHECK(hpm_med_pending(&m, 3) == 0 && hpm_med_plug_count(&m, 3) == 0 && f.reg[3][0x14][0] == 0x02);
	f.fail_write_reg = -1;
	CHECK(hpm_med_irq(&m, 3) == 1 && hpm_med_plug_count(&m, 3) == 1);
	CHECK(hpm_med_ack(&m, 3, 1) == TB_OK);
	/* read of 0x14 fails: bus error, nothing lost */
	f.fail_read_reg = 0x14; f.reg[3][0x14][0] = 0x02;
	CHECK(hpm_med_irq(&m, 3) == HPM_MED_ERR_BUS && f.reg[3][0x14][0] == 0x02);
	f.fail_read_reg = -1;
	/* 0x5f fails after the clear: event is still queued, flagged stale */
	f.fail_read_reg = 0x5f;
	CHECK(hpm_med_irq(&m, 3) == 1);
	CHECK(hpm_med_get(&m, 3, &ev) == TB_OK && (ev.flags & HPM_EV_F_DATA_ERR) && !(ev.flags & HPM_EV_F_STATUS_ERR));
	CHECK(ev.plug_count == 2);
}

static void test_lists(void)
{
	/* 4CCs, big-endian packed: 'SSPS' 'SCfg' 'DRST' allowed; 'VDMs' 'USBd' 'DFUf' 'DIAG' not (no value cited) */
	CHECK(hpm_med_cmd_allowed(2, 0x53535053u));
	CHECK(hpm_med_cmd_allowed(3, 0x53436667u));
	CHECK(hpm_med_cmd_allowed(3, 0x44525354u));
	CHECK(!hpm_med_cmd_allowed(2, 0x56444d73u));
	CHECK(!hpm_med_cmd_allowed(2, 0x44494147u));
	CHECK(!hpm_med_cmd_allowed(1, 0x53535053u)); /* port 1 */
	CHECK(hpm_med_reg_read_allowed(0x1a) && hpm_med_reg_read_allowed(0x5f) && hpm_med_reg_read_allowed(0x48));
	CHECK(!hpm_med_reg_read_allowed(0x14) && !hpm_med_reg_read_allowed(0x16) && !hpm_med_reg_read_allowed(0x18));
	CHECK(!hpm_med_reg_read_allowed(0x08) && !hpm_med_reg_read_allowed(0x09) && !hpm_med_reg_read_allowed(0x50));
}

/* Replay: verbatim `hpm: trace` lines from the console-m1.log files of the hwruns archive, prefix and
 * suffix included. The fake register file is loaded from the line, the mediator serviced, and the
 * result compared with the hand decode of */
struct replay { const char *line; unsigned seq; uint8_t int0, int1; uint32_t data_raw, status_raw;
		uint32_t tmask; int cio, gen; uint32_t status_n; };

static void load_trace(struct fake *f, unsigned port, const struct hpm_trace *t)
{
	memcpy(f->reg[port][0x14], t->int_raw, 11);
	memcpy(f->reg[port][0x1a], t->status, 5);
	memcpy(f->reg[port][0x5f], t->data, 5);
}

static void test_replay(void)
{
	/* int=0305..: bytes 03 05 -> raw bits 0, 1, 8, 10 (app, plug, status, data).
	 * status 1d b2 00 10 -> 0x1000b21d: R0=1, (R&0xe)=0xc != 8 -> bit 1, R5=R6=0, R10:9 = 1 -> 0x13.
	 * status 1d b6 0c 10 -> 0x100cb61d: R10:9 = 3 -> 0x33.
	 * status fd 82 82 10 -> 0x108282fd: R0, not-Ra, R5 (src), R6 (dfp), R10:9 = 1 -> 0x1f.
	 * data 93 00 80 98 -> 0x98800093: USB2 + CIO, gen 3; 93 00 00 90 -> 0x90000093: USB2 only;
	 * 00 90 -> 0x90000013: R0, R1, R4 -> USB2 only. */
	static const struct replay r[] = {
		{ "[uptime 14.965] hpm: trace #1 +0ms pwr=0x00 int=0305000000000000000000 status=1db2001000 data=9300809800 mode=APP plug=1 usb2=1 usb3=0 dp=0 tbt=1 ufp=1 | pmu boot_stage=0x30 error_count=1 error_stage=0x30",
		  1, 0x03, 0x05, 0x98800093u, 0x1000b21du, HPM_TR_MASK(HPM_TR_USB2) | HPM_TR_MASK(HPM_TR_CIO), 1, 3, 0x13 },
		{ "hpm: trace #18 +86711ms pwr=0x07 int=0305000000000000000000 status=1db60c1000 data=9300009000 mode=APP plug=1 usb2=1 usb3=0 dp=0 tbt=0 ufp=1 | pmu boot_stage=0x30 error_count=1 error_stage=0x30",
		  18, 0x03, 0x05, 0x90000093u, 0x100cb61du, HPM_TR_MASK(HPM_TR_USB2), 0, 2, 0x33 },
		{ "[uptime 24.952] hpm: trace #3 +10000ms pwr=0x00 int=0305000000000000000000 status=fd82821000 data=1300009000 mode=APP plug=1 usb2=1 usb3=0 dp=0 tbt=0 ufp=0 | pmu boot_stage=0x30 error_count=0 error_stage=0x30",
		  3, 0x03, 0x05, 0x90000013u, 0x108282fdu, HPM_TR_MASK(HPM_TR_USB2), 0, 2, 0x1f },
	};
	struct fake f; struct hpm_med m; struct hpm_med_bus b; struct hpm_med_event ev; struct hpm_trace t;
	unsigned i;
	fake_init(&f); b = bus_of(&f); hpm_med_init(&m, &b);
	CHECK(hpm_med_enable(&m, 2) == TB_OK);
	for (i = 0; i < sizeof r / sizeof r[0]; i++) {
		CHECK(hpm_med_parse_trace(r[i].line, &t) == TB_OK);
		CHECK(t.seq == r[i].seq && t.int_raw[0] == r[i].int0 && t.int_raw[1] == r[i].int1);
		CHECK(memcmp(t.mode, "APP ", 4) == 0 || memcmp(t.mode, "APP", 3) == 0);
		load_trace(&f, 2, &t);
		CHECK(hpm_med_irq(&m, 2) == 1);
		CHECK(f.reg[2][0x14][0] == 0 && f.reg[2][0x14][1] == 0); /* both bytes cleared */
		CHECK(hpm_med_get(&m, 2, &ev) == TB_OK);
		CHECK(ev.seq == i + 1 && ev.plug_count == i + 1); /* each line carries the plug bit */
		CHECK(ev.int_raw[0] == 0x03 && ev.int_raw[1] == 0x05 && (ev.flags & HPM_EV_F_REREAD));
		CHECK(ev.data_raw == r[i].data_raw && ev.status_raw == r[i].status_raw);
		CHECK(hpm_transport_mask(ev.data_n) == r[i].tmask);
		CHECK(hpm_cio_present(ev.data_n) == r[i].cio);
		CHECK(hpm_cio_generation(ev.data_n) == r[i].gen);
		CHECK(ev.status_n == r[i].status_n);
		CHECK(hpm_med_ack(&m, 2, ev.seq) == TB_OK);
	}
	/* malformed lines */
	CHECK(hpm_med_parse_trace("hpm: trace #1 +0ms pwr=0x00 int=03 status=1db2001000 data=9300809800 mode=APP", &t) == TB_ERR_INVAL);
	CHECK(hpm_med_parse_trace("hpm: trace #1 +0ms pwr=0x00 int=0305000000000000000000 data=9300809800 mode=APP", &t) == TB_ERR_INVAL);
	CHECK(hpm_med_parse_trace("hpm: trace #1 +0ms pwr=0x00 int=03050000000000000000zz status=1db2001000 data=9300809800 mode=APP", &t) == TB_ERR_INVAL);
	CHECK(hpm_med_parse_trace("some other console line", &t) == TB_ERR_INVAL);
}

int main(void)
{
	test_hpm0_refused();
	test_mask();
	test_no_loss();
	test_failures();
	test_lists();
	test_replay();
	if (fails) { printf("hpm_mediator: %d failures\n", fails); return 1; }
	printf("hpm_mediator ok\n");
	return 0;
}
