/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
// TB_SOURCES: obcm_pkt.c
// TB_TESTSRC: fabsim.c
/* test_obcm_pkt: libobcm packet layer.
 *
 * GOLDEN DATA: every expected byte string below was derived by hand from the field layout of the
 * observed frames and CRC'd with an independent bit-serial CRC32C written in Python (not with obcm_crc32c). The CRC32C check values for "123456789" and the
 * 32-byte patterns are the public RFC 3720 appendix B.4 / Castagnoli check values.
 * fabsim is an independent implementation (own CRC, own parser) of the receiving side.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "obcm_pkt.h"
#include "fabsim.h"

static int g_fail;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); g_fail++; } } while (0)

struct be { unsigned delays, allocs, frees; };
static uint32_t b_read(void *c, uint64_t a) { (void)c; (void)a; return 0; }
static void b_write(void *c, uint64_t a, uint32_t v) { (void)c; (void)a; (void)v; }
static int b_poll(void *c, uint64_t a, uint32_t m, uint32_t w, uint32_t t) { (void)c; (void)a; (void)m; (void)w; (void)t; return TB_ERR_TIMEOUT; }
static void b_delay(void *c, uint32_t us) { (void)us; ((struct be *)c)->delays++; }
static void *b_alloc(void *c, size_t n) { ((struct be *)c)->allocs++; return malloc(n); }
static void b_free(void *c, void *p) { ((struct be *)c)->frees++; free(p); }

static uint32_t xs_state;
static uint32_t xs(void) { uint32_t x = xs_state; x ^= x << 13; x ^= x >> 17; x ^= x << 5; return xs_state = x; }

static void test_crc(void)
{
	uint8_t z[32], f[32], up[32], dn[32];
	int i;

	for (i = 0; i < 32; i++) { z[i] = 0; f[i] = 0xff; up[i] = (uint8_t)i; dn[i] = (uint8_t)(31 - i); }
	CHECK(obcm_crc32c((const uint8_t *)"123456789", 9) == 0xe3069283u);
	CHECK(obcm_crc32c(z, 32) == 0x8a9136aau);
	CHECK(obcm_crc32c(f, 32) == 0x62a8ab43u);
	CHECK(obcm_crc32c(up, 32) == 0x46dd794eu);
	CHECK(obcm_crc32c(dn, 32) == 0x113fdb5cu);
	CHECK(obcm_crc32c(z, 0) == 0);
}

static void test_route(void)
{
	uint64_t r;
	uint8_t p[7] = { 1, 2, 3, 4, 5, 6, 7 };

	CHECK(obcm_route_from_path(p, 2, &r) == TB_OK && r == 0x0201ull);
	CHECK(obcm_route_depth(r) == 2 && obcm_route_level(r, 1) == 2 && obcm_route_level(r, 2) == 0);
	CHECK(obcm_route_from_path(p, 7, &r) == TB_OK);
	CHECK(r == ((0x07ull << 48) | (0x06ull << 40) | (0x05ull << 32) | 0x04030201ull));
	CHECK(obcm_route_depth(r) == 7 && obcm_route_valid(r));
	CHECK(obcm_route_from_path(p, 8, &r) == TB_ERR_INVAL);
	p[0] = 0; CHECK(obcm_route_from_path(p, 1, &r) == TB_ERR_INVAL);
	p[0] = 64; CHECK(obcm_route_from_path(p, 1, &r) == TB_ERR_INVAL);
	CHECK(obcm_route_valid(0) && obcm_route_valid(OBCM_ROUTE_CM | 1));
	CHECK(!obcm_route_valid(0x0100ull));       /* level 1 set after a zero level 0 */
	CHECK(!obcm_route_valid(0x40ull));         /* reserved bit 6 of level 0 */
	CHECK(!obcm_route_valid(1ull << 62));
}

static void expect_frame(const uint8_t *got, int n, const uint8_t *want, size_t wn, int line)
{
	if (n < 0 || (size_t)n != wn || memcmp(got, want, wn)) {
		printf("FAIL golden at line %d (n=%d)\n", line, n);
		g_fail++;
	}
}

static void test_golden(void)
{
	/* hand-derived: route, router space, adapter 0, offset 0, 1 dword, seq 0: header 0x04002000 */
	static const uint8_t rd_router_cs0[16] = { 0,0,0,0, 0,0,0,1, 0x04,0x00,0x20,0x00, 0x17,0xd8,0x08,0x00 };
	/* route [1,2], adapter space, adapter 3, offset 2, 1 dword, seq 3: header 0x1a182002 */
	static const uint8_t rd_adapter[16] = { 0,0,0,0, 0,0,0x02,0x01, 0x1a,0x18,0x20,0x02, 0xbe,0xf9,0x5b,0xd2 };
	/* route 0 (host), router space, offset 5, 1 dword = 0x80000000 (ROUTER_CS_5.CV) */
	static const uint8_t wr_cs5[20] = { 0,0,0,0, 0,0,0,0, 0x04,0x00,0x20,0x05, 0x80,0,0,0, 0x6c,0x6d,0x16,0x29 };
	/* notification: route, event 0x2a, adapter 3, PG = 3 (hot unplug): word 0xc000032a */
	static const uint8_t notif[16] = { 0,0,0,0, 0,0,0,1, 0xc0,0x00,0x03,0x2a, 0x95,0xcf,0x42,0x56 };
	/* plug event: route, adapter 3, bit 31 set */
	static const uint8_t plug[16] = { 0,0,0,0, 0,0,0,1, 0x80,0x00,0x00,0x03, 0x52,0x81,0xe0,0x3a };
	uint8_t buf[OBCM_FRAME_MAX];
	struct obcm_hdr h, d;
	struct obcm_notif n, nd;
	struct obcm_plug p, pd;
	uint32_t data[OBCM_MAX_DWORDS] = { 0x80000000u };

	h.route = 1; h.space = 2; h.adapter = 0; h.offset = 0; h.ndw = 1; h.seq = 0;
	expect_frame(buf, obcm_encode_read_req(buf, sizeof(buf), &h), rd_router_cs0, 16, __LINE__);
	CHECK(obcm_decode_read_req(rd_router_cs0, 16, &d) == TB_OK);
	CHECK(d.route == 1 && d.space == 2 && d.adapter == 0 && d.offset == 0 && d.ndw == 1 && d.seq == 0);

	h.route = 0x0201; h.space = 1; h.adapter = 3; h.offset = 2; h.ndw = 1; h.seq = 3;
	expect_frame(buf, obcm_encode_read_req(buf, sizeof(buf), &h), rd_adapter, 16, __LINE__);
	CHECK(obcm_decode_read_req(rd_adapter, 16, &d) == TB_OK);
	CHECK(d.route == 0x0201 && d.space == 1 && d.adapter == 3 && d.offset == 2 && d.ndw == 1 && d.seq == 3);

	h.route = 0; h.space = 2; h.adapter = 0; h.offset = 5; h.ndw = 1; h.seq = 0;
	expect_frame(buf, obcm_encode_write_req(buf, sizeof(buf), &h, data), wr_cs5, 20, __LINE__);
	CHECK(obcm_decode_write_req(wr_cs5, 20, &d, data) == TB_OK && d.offset == 5 && data[0] == 0x80000000u);

	n.route = 1; n.event_code = 0x2a; n.adapter = 3; n.pg = OBCM_NOTIF_PG_UNPLUG;
	expect_frame(buf, obcm_encode_notif(buf, sizeof(buf), &n), notif, 16, __LINE__);
	CHECK(obcm_decode_notif(notif, 16, &nd) == TB_OK && nd.event_code == 0x2a && nd.adapter == 3 && nd.pg == 3 && nd.route == 1);

	p.route = 1; p.adapter = 3; p.unplug = 1;
	expect_frame(buf, obcm_encode_plug(buf, sizeof(buf), &p), plug, 16, __LINE__);
	CHECK(obcm_decode_plug(plug, 16, &pd) == TB_OK && pd.adapter == 3 && pd.unplug == 1 && pd.route == 1);
}

static int hdr_eq(const struct obcm_hdr *a, const struct obcm_hdr *b)
{
	return a->route == b->route && a->space == b->space && a->adapter == b->adapter &&
	       a->offset == b->offset && a->ndw == b->ndw && a->seq == b->seq;
}

static void test_roundtrip(void)
{
	uint8_t buf[OBCM_FRAME_MAX];
	uint32_t in[OBCM_MAX_DWORDS], out[OBCM_MAX_DWORDS];
	unsigned i, k;

	xs_state = 12345;
	for (k = 0; k < 2000; k++) {
		struct obcm_hdr h, d;
		uint8_t path[7];
		unsigned depth = xs() % 8;
		int n;

		for (i = 0; i < depth; i++) path[i] = (uint8_t)(1 + xs() % 63);
		CHECK(obcm_route_from_path(path, depth, &h.route) == TB_OK);
		if (xs() & 1) h.route |= OBCM_ROUTE_CM;
		h.space = (uint8_t)(xs() & 3); h.adapter = (uint8_t)(xs() & 63); h.offset = (uint16_t)(xs() & 0x1fff);
		h.ndw = (uint8_t)(1 + xs() % OBCM_MAX_DWORDS); h.seq = (uint8_t)(xs() & 3);
		for (i = 0; i < h.ndw; i++) in[i] = xs();

		n = obcm_encode_read_req(buf, sizeof(buf), &h);
		CHECK(n == 16 && obcm_decode_read_req(buf, (size_t)n, &d) == TB_OK && hdr_eq(&h, &d));
		n = obcm_encode_write_req(buf, sizeof(buf), &h, in);
		CHECK(n == 16 + 4 * h.ndw && obcm_decode_write_req(buf, (size_t)n, &d, out) == TB_OK &&
		      hdr_eq(&h, &d) && !memcmp(in, out, 4u * h.ndw));
		n = obcm_encode_read_resp(buf, sizeof(buf), &h, in);
		CHECK(n == 16 + 4 * h.ndw && obcm_decode_read_resp(buf, (size_t)n, &d, out) == TB_OK &&
		      !memcmp(in, out, 4u * h.ndw));
		n = obcm_encode_write_resp(buf, sizeof(buf), &h);
		CHECK(n == 16 && obcm_decode_write_resp(buf, (size_t)n, &d) == TB_OK && d.offset == h.offset);
	}
	/* limits */
	{
		struct obcm_hdr h = { 1, 2, 0, 0, 1, 0 };

		CHECK(obcm_encode_read_req(buf, sizeof(buf), &h) == 16);
		h.ndw = 61; CHECK(obcm_encode_write_req(buf, sizeof(buf), &h, in) == TB_ERR_INVAL);
		h.ndw = 60; CHECK(obcm_encode_write_req(buf, sizeof(buf), &h, in) == 256);
		CHECK(obcm_encode_write_req(buf, 255, &h, in) == TB_ERR_INVAL);
		h.ndw = 0; CHECK(obcm_encode_read_req(buf, sizeof(buf), &h) == TB_ERR_INVAL);
		CHECK(obcm_encode_write_resp(buf, sizeof(buf), &h) == 16);
		h.ndw = 1; h.offset = 0x2000; CHECK(obcm_encode_read_req(buf, sizeof(buf), &h) == TB_ERR_INVAL);
		h.offset = 0; h.seq = 4; CHECK(obcm_encode_read_req(buf, sizeof(buf), &h) == TB_ERR_INVAL);
		h.seq = 0; h.adapter = 64; CHECK(obcm_encode_read_req(buf, sizeof(buf), &h) == TB_ERR_INVAL);
		h.adapter = 0; h.space = 4; CHECK(obcm_encode_read_req(buf, sizeof(buf), &h) == TB_ERR_INVAL);
		h.space = 2; h.route = 0x100; CHECK(obcm_encode_read_req(buf, sizeof(buf), &h) == TB_ERR_INVAL);
	}
	{
		struct obcm_errack e = { 0x0201, 0x00000007u, 7 }, d;

		CHECK(obcm_encode_errack(buf, sizeof(buf), &e) == 16 && obcm_decode_errack(buf, 16, &d) == TB_OK &&
		      d.raw == 7 && d.code == 7 && d.route == 0x0201);
	}
}

static void test_decode_errors(void)
{
	uint8_t buf[OBCM_FRAME_MAX], t[OBCM_FRAME_MAX + 4];
	uint32_t data[OBCM_MAX_DWORDS] = { 1, 2, 3 }, out[OBCM_MAX_DWORDS];
	struct obcm_hdr h = { 1, 2, 0, 4, 3, 1 }, d;
	int n = obcm_encode_write_req(buf, sizeof(buf), &h, data);

	CHECK(n == 28);
	memcpy(t, buf, 28); t[5] ^= 1;
	CHECK(obcm_decode_write_req(t, 28, &d, out) == OBCM_ERR_CRC);
	CHECK(obcm_decode_write_req(buf, 27, &d, out) == OBCM_ERR_LEN);
	CHECK(obcm_decode_write_req(buf, 24, &d, out) != TB_OK);
	CHECK(obcm_decode_write_req(buf, 0, &d, out) == OBCM_ERR_LEN);
	CHECK(obcm_decode_write_req(NULL, 28, &d, out) == OBCM_ERR_LEN);
	/* a read request fed to the write decoder: length does not match its own length field */
	h.ndw = 3; n = obcm_encode_read_req(buf, sizeof(buf), &h);
	CHECK(obcm_decode_write_req(buf, (size_t)n, &d, out) == OBCM_ERR_LEN);
	/* valid CRC but length field says 3 dwords while the frame has 4 */
	n = obcm_encode_write_req(buf, sizeof(buf), &h, data);
	memcpy(t, buf, (size_t)n - 4); memset(t + n - 4, 0, 4);
	{ uint32_t c = obcm_crc32c(t, (size_t)n); t[n] = (uint8_t)(c >> 24); t[n+1] = (uint8_t)(c >> 16); t[n+2] = (uint8_t)(c >> 8); t[n+3] = (uint8_t)c; }
	CHECK(obcm_decode_write_req(t, (size_t)n + 4, &d, out) == OBCM_ERR_LEN);
	/* oversized frame */
	CHECK(obcm_decode_read_req(t, 260, &d) == OBCM_ERR_LEN);
	/* notification with the wrong size */
	{ struct obcm_notif nn = { 1, 1, 1, 0 }, nd; n = obcm_encode_notif(buf, sizeof(buf), &nn);
	  CHECK(obcm_decode_notif(buf, 12, &nd) == OBCM_ERR_LEN && obcm_decode_notif(buf, (size_t)n, &nd) == TB_OK); }
}

struct world { struct be be; struct tb_ops ops; struct fabsim *sim; struct obcm_xport xp; struct obcm_cfg cfg; int host, ts5, xdr; };

static void world_init(struct world *w)
{
	memset(w, 0, sizeof(*w));
	w->ops.ctx = &w->be; w->ops.read32 = b_read; w->ops.write32 = b_write; w->ops.poll32 = b_poll;
	w->ops.delay_us = b_delay; w->ops.alloc = b_alloc; w->ops.free = b_free;
	w->sim = fabsim_create(&w->ops);
	w->host = fabsim_preset_host(w->sim);
	w->ts5 = fabsim_preset_ts5(w->sim, w->host);
	w->xdr = fabsim_preset_xdr(w->sim, w->ts5, 3);
	w->xp.ctx = w->sim; w->xp.xfer = fabsim_xfer;
	obcm_cfg_init(&w->cfg, &w->ops, &w->xp, 1000);
}

static void world_done(struct world *w)
{
	fabsim_destroy(w->sim);
	CHECK(w->be.allocs == w->be.frees);
}

static void test_sim_rw(void)
{
	struct world w;
	uint32_t v, blk[64];
	uint64_t rt;
	unsigned i;

	world_init(&w);
	CHECK(w.host == 0 && w.ts5 == 1 && w.xdr == 2);
	/* host ROUTER_CS_0: vendor 0x05AC product 0x2012 (ADT vid-did) */
	CHECK(obcm_cfg_read(&w.cfg, 0, OBCM_SPACE_ROUTER, 0, 0, 1, &v) == TB_OK && v == 0x201205acu);
	/* ROUTER_CS_1: upstream 7, max adapter 11, depth 0 */
	CHECK(obcm_cfg_read(&w.cfg, 0, OBCM_SPACE_ROUTER, 0, 1, 1, &v) == TB_OK && ((v >> 8) & 0x3f) == 7 && ((v >> 14) & 0x3f) == 11 && ((v >> 20) & 7) == 0);
	/* adapter 3 of the host is PCIe down 0x100101 (ADT portmap) */
	CHECK(obcm_cfg_read(&w.cfg, 0, OBCM_SPACE_ADAPTER, 3, 2, 1, &v) == TB_OK && v == 0x100101u);
	/* write then read back ROUTER_CS_5 */
	v = OBCM_CS5_CV | OBCM_CS5_USB_HC_ON;
	CHECK(obcm_cfg_write(&w.cfg, 0, OBCM_SPACE_ROUTER, 0, OBCM_ROUTER_CS_5, 1, &v) == TB_OK);
	v = 0; CHECK(obcm_cfg_read(&w.cfg, 0, OBCM_SPACE_ROUTER, 0, OBCM_ROUTER_CS_5, 1, &v) == TB_OK && v == (OBCM_CS5_CV | OBCM_CS5_USB_HC_ON));
	/* read-only register: write ignored */
	v = 0; CHECK(obcm_cfg_write(&w.cfg, 0, OBCM_SPACE_ROUTER, 0, 0, 1, &v) == TB_OK);
	CHECK(obcm_cfg_read(&w.cfg, 0, OBCM_SPACE_ROUTER, 0, 0, 1, &v) == TB_OK && v == 0x201205acu);
	/* the TS5 behind host adapter 1 (GUESS shape) and the XDR behind it */
	CHECK(fabsim_route_of(w.sim, w.ts5, &rt) == TB_OK && rt == 1);
	CHECK(obcm_cfg_read(&w.cfg, rt, OBCM_SPACE_ROUTER, 0, 1, 1, &v) == TB_OK && ((v >> 20) & 7) == 1 && ((v >> 8) & 0x3f) == 1);
	CHECK(fabsim_route_of(w.sim, w.xdr, &rt) == TB_OK && rt == 0x0301);
	CHECK(obcm_cfg_read(&w.cfg, rt, OBCM_SPACE_ROUTER, 0, 1, 1, &v) == TB_OK && ((v >> 20) & 7) == 2);
	/* 64 dwords = two chunks (60 + 4), sequence numbers cycle */
	for (i = 0; i < 64; i++) blk[i] = 0xa0000000u + i;
	CHECK(obcm_cfg_write(&w.cfg, 0, OBCM_SPACE_ADAPTER, 1, 0, 64, blk) == TB_OK);
	memset(blk, 0, sizeof(blk));
	CHECK(obcm_cfg_read(&w.cfg, 0, OBCM_SPACE_ADAPTER, 1, 0, 64, blk) == TB_OK);
	CHECK(blk[0] == 0xa0000000u && blk[1] == 0xa0000001u && blk[2] == 0x00000001u /* ADP_CS_2 read-only */ && blk[63] == 0xa000003fu);
	/* errors from the device */
	CHECK(obcm_cfg_read(&w.cfg, 0x0f, OBCM_SPACE_ROUTER, 0, 0, 1, &v) == OBCM_ERR_DEVICE && w.cfg.last_error != 0);
	CHECK(obcm_cfg_read(&w.cfg, 0, OBCM_SPACE_ADAPTER, 0, 0, 1, &v) == OBCM_ERR_DEVICE);   /* adapter 0 in adapter space */
	CHECK(obcm_cfg_read(&w.cfg, 0, OBCM_SPACE_ADAPTER, 12, 0, 1, &v) == OBCM_ERR_DEVICE);  /* beyond MaxAdapter */
	CHECK(obcm_cfg_read(&w.cfg, 0, OBCM_SPACE_ROUTER, 0, 0x1fff, 2, blk) != TB_OK);
	CHECK(obcm_cfg_read(&w.cfg, 0, OBCM_SPACE_PATH, 0, 0, 1, &v) == OBCM_ERR_DEVICE);      /* path space not modelled */
	CHECK(obcm_cfg_read(&w.cfg, 0x100, OBCM_SPACE_ROUTER, 0, 0, 1, &v) == TB_ERR_INVAL);   /* invalid route string */
	CHECK(obcm_cfg_read(&w.cfg, 0, OBCM_SPACE_ROUTER, 0, 0, 0, &v) == TB_ERR_INVAL);
	world_done(&w);
}

static void test_faults_and_events(void)
{
	struct world w;
	uint32_t v;
	uint8_t ev[16];
	size_t el;
	uint8_t pdf;
	struct obcm_plug p;

	world_init(&w);
	w.sim->drop_next = 1;
	CHECK(obcm_cfg_read(&w.cfg, 0, OBCM_SPACE_ROUTER, 0, 0, 1, &v) == TB_ERR_TIMEOUT);
	w.sim->corrupt_next = 1;
	CHECK(obcm_cfg_read(&w.cfg, 0, OBCM_SPACE_ROUTER, 0, 0, 1, &v) == OBCM_ERR_CRC);
	w.sim->truncate_next = 1;
	CHECK(obcm_cfg_read(&w.cfg, 0, OBCM_SPACE_ROUTER, 0, 0, 1, &v) != TB_OK);
	w.sim->wrong_seq_next = 1;
	CHECK(obcm_cfg_read(&w.cfg, 0, OBCM_SPACE_ROUTER, 0, 0, 1, &v) == OBCM_ERR_PROTO);
	CHECK(obcm_cfg_read(&w.cfg, 0, OBCM_SPACE_ROUTER, 0, 0, 1, &v) == TB_OK);   /* recovers */
	/* hot unplug of the TS5 from host adapter 1 */
	CHECK(fabsim_pop_event(w.sim, ev, sizeof(ev), &el, &pdf) == TB_ERR_TIMEOUT);
	CHECK(fabsim_unplug(w.sim, w.host, 1) == TB_OK);
	CHECK(fabsim_pop_event(w.sim, ev, sizeof(ev), &el, &pdf) == TB_OK && pdf == OBCM_PDF_PLUG_EVENT);
	CHECK(obcm_decode_plug(ev, el, &p) == TB_OK && p.route == 0 && p.adapter == 1 && p.unplug == 1);
	CHECK(obcm_cfg_read(&w.cfg, 1, OBCM_SPACE_ROUTER, 0, 0, 1, &v) == OBCM_ERR_DEVICE);      /* gone */
	CHECK(obcm_cfg_read(&w.cfg, 0x0301, OBCM_SPACE_ROUTER, 0, 0, 1, &v) == OBCM_ERR_DEVICE); /* XDR behind it too */
	CHECK(obcm_cfg_read(&w.cfg, 0, OBCM_SPACE_ROUTER, 0, 0, 1, &v) == TB_OK);                /* host still there */
	world_done(&w);
}

static void test_router_ops(void)
{
	struct world w;
	uint8_t drom[40];
	uint32_t d[16], meta, v;
	int sup = -1, i;

	world_init(&w);
	for (i = 0; i < 40; i++) drom[i] = (uint8_t)(0x10 + i);
	CHECK(fabsim_set_drom(w.sim, w.host, drom, sizeof(drom)) == TB_OK);
	/* DROM chunk: bytes 4..11 -> two dwords, little-endian packing in the sim (GUESS) */
	CHECK(obcm_drom_read(&w.cfg, 0, 4, 2, d) == TB_OK && d[0] == 0x17161514u && d[1] == 0x1b1a1918u);
	CHECK(obcm_drom_read(&w.cfg, 0, 0, 16, d) == TB_OK && d[0] == 0x13121110u && d[9] == 0x37363534u && d[10] == 0);
	CHECK(obcm_drom_read(&w.cfg, 0, 0, 17, d) == TB_ERR_INVAL);
	CHECK(obcm_drom_read(&w.cfg, 0, 0, 0, d) == TB_ERR_INVAL);
	/* capability get / set (the supported set is a GUESS in the sim) */
	CHECK(obcm_router_cap_get(&w.cfg, 0, 1, &sup) == TB_OK && sup == 1);
	CHECK(obcm_router_cap_get(&w.cfg, 0, 5, &sup) == TB_OK && sup == 0);
	CHECK(obcm_router_cap_set(&w.cfg, 0, 1, 1) == TB_OK && w.sim->r[0].cap_enabled == 2u);
	CHECK(obcm_router_cap_set(&w.cfg, 0, 1, 0) == TB_OK && w.sim->r[0].cap_enabled == 0u);
	CHECK(obcm_router_cap_set(&w.cfg, 0, 5, 1) == OBCM_ERR_NOTSUP);
	/* unsupported / unknown-semantics ops answer ONS in the sim */
	CHECK(obcm_router_op(&w.cfg, 0, OBCM_OP_BUFFER_ALLOC_REQUEST, 1, NULL, NULL, NULL) == OBCM_ERR_NOTSUP);
	/* allowlist: persistent / unused opcodes are refused and nothing is written */
	{
		unsigned op, nw;
		static const uint8_t bad[] = { OBCM_OP_NVM_WRITE, OBCM_OP_NVM_AUTH_WRITE, OBCM_OP_NVM_READ,
			OBCM_OP_NVM_SET_OFFSET, OBCM_OP_NVM_GET_SECTOR_SIZE, OBCM_OP_QUERY_DP_RESOURCE,
			OBCM_OP_ALLOC_DP_RESOURCE, OBCM_OP_BLOCK_SIDEBAND, 0x00, 0x7f, 0xff };
		for (nw = 0; nw < sizeof(bad); nw++)
			CHECK(obcm_router_op(&w.cfg, 0, bad[nw], 0, NULL, NULL, NULL) == OBCM_ERR_OPCODE);
		for (op = 0; op < 256; op++)
			CHECK(obcm_router_op_allowed((uint8_t)op) ==
			      (op == OBCM_OP_DROM_READ || op == OBCM_OP_GET_CAPABILITIES ||
			       op == OBCM_OP_SET_CAPABILITIES || op == OBCM_OP_BUFFER_ALLOC_REQUEST));
	}
	/* op on a device router through a route */
	CHECK(obcm_router_cap_get(&w.cfg, 1, 0, &sup) == TB_OK && sup == 1);
	/* slow completion: op_busy_reads = 3 means the third read of ROUTER_CS_26 sees completion, so two polls
	 * show OV and two delays are requested through ops */
	w.sim->op_busy_reads = 3; w.be.delays = 0;
	CHECK(obcm_router_cap_get(&w.cfg, 0, 1, &sup) == TB_OK && sup == 1 && w.be.delays == 2);
	/* a hung router: bounded by op_tries, delays = tries - 1 */
	w.sim->op_busy_reads = 0; w.sim->op_hang = 1; w.cfg.op_tries = 5; w.be.delays = 0;
	CHECK(obcm_router_cap_get(&w.cfg, 0, 1, &sup) == TB_ERR_TIMEOUT && w.be.delays == 4);
	/* nonzero status field (DROM chunk of 31 dwords written by hand: sim answers status 1) */
	w.sim->op_hang = 0; meta = (0u) | (31u << OBCM_DROM_META_DW_SHIFT);
	CHECK(obcm_router_op(&w.cfg, 0, OBCM_OP_DROM_READ, meta, NULL, NULL, NULL) == OBCM_ERR_OPSTATUS);
	/* ROUTER_CS_26 is clear afterwards */
	CHECK(obcm_cfg_read(&w.cfg, 0, OBCM_SPACE_ROUTER, 0, OBCM_ROUTER_CS_OP_CMD, 1, &v) == TB_OK && !(v & OBCM_OPCMD_OV));
	world_done(&w);
}

/* Fuzz: random and mutated frames into every decoder and into fabsim_handle. Buffers are exact-size
 * heap blocks so an over-read is visible under ASan (TB_CFLAGS="-fsanitize=address,undefined"). */
static void test_fuzz(void)
{
	struct world w;
	unsigned k, i, calls = 0;
	uint8_t seedbuf[OBCM_FRAME_MAX], resp[256], rpdf;
	uint32_t data[OBCM_MAX_DWORDS], out[OBCM_MAX_DWORDS];

	world_init(&w);
	xs_state = 0xc0ffee11u;
	for (i = 0; i < OBCM_MAX_DWORDS; i++) data[i] = xs();
	for (k = 0; k < 60000; k++) {
		size_t len;
		uint8_t *f;
		int mode = (int)(xs() % 4), n;
		struct obcm_hdr h, d;
		struct obcm_notif nn;
		struct obcm_plug pp;
		struct obcm_errack ee;
		size_t rl;

		h.route = 0; h.space = (uint8_t)(xs() & 3); h.adapter = (uint8_t)(xs() % 13); h.offset = (uint16_t)(xs() % 70);
		h.ndw = (uint8_t)(1 + xs() % 62 % 61); h.seq = (uint8_t)(xs() & 3);
		if (xs() & 1) h.route = (uint64_t)(1 + xs() % 12);
		if (mode == 0) {                 /* pure noise */
			len = xs() % 300;
			f = malloc(len ? len : 1);
			for (i = 0; i < len; i++) f[i] = (uint8_t)xs();
		} else {                         /* valid frame, mutated and/or cut short */
			n = (xs() & 1) ? obcm_encode_write_req(seedbuf, sizeof(seedbuf), &h, data) :
					 obcm_encode_read_req(seedbuf, sizeof(seedbuf), &h);
			if (n < 0) { n = obcm_encode_read_req(seedbuf, sizeof(seedbuf), &h); }
			if (n < 0) continue;
			len = (size_t)n;
			if (mode == 2 && len > 1) len -= xs() % len;      /* short */
			f = malloc(len ? len : 1);
			memcpy(f, seedbuf, len);
			if (mode >= 1 && len) { unsigned m = xs() % 3; while (m--) f[xs() % len] ^= (uint8_t)(1u << (xs() & 7)); }
			if (mode == 3 && len >= 4) {                       /* mutate then fix the CRC so the field checks run */
				uint32_t c;
				f[xs() % (len - 4)] ^= (uint8_t)xs();
				c = obcm_crc32c(f, len - 4);
				f[len-4] = (uint8_t)(c >> 24); f[len-3] = (uint8_t)(c >> 16); f[len-2] = (uint8_t)(c >> 8); f[len-1] = (uint8_t)c;
			}
		}
		/* every decoder must return without crashing; an OK decode must re-encode to the same bytes
		 * unless it carries reserved bits (header bits 31:29, invalid route) */
		if (obcm_decode_read_req(f, len, &d) == TB_OK) {
			uint8_t re[OBCM_FRAME_MAX];
			int rn = obcm_encode_read_req(re, sizeof(re), &d);
			CHECK(rn < 0 || ((size_t)rn == len && !memcmp(re, f, len)) || (f[8] >> 5) != 0);
		}
		if (obcm_decode_write_req(f, len, &d, out) == TB_OK) {
			uint8_t re[OBCM_FRAME_MAX];
			int rn = obcm_encode_write_req(re, sizeof(re), &d, out);
			CHECK(rn < 0 || ((size_t)rn == len && !memcmp(re, f, len)) || (f[8] >> 5) != 0);
		}
		(void)obcm_decode_read_resp(f, len, &d, out);
		(void)obcm_decode_write_resp(f, len, &d);
		(void)obcm_decode_notif(f, len, &nn);
		(void)obcm_decode_plug(f, len, &pp);
		(void)obcm_decode_errack(f, len, &ee);
		/* the simulator must also survive and, when it answers, answer with a decodable frame */
		for (i = 1; i <= 2; i++) {
			calls++;
			if (fabsim_handle(w.sim, f, len, (uint8_t)i, resp, sizeof(resp), &rl, &rpdf) != TB_OK) continue;
			if (rl) {
				CHECK(rl >= 16 && rl <= 256);
				if (rpdf == OBCM_PDF_ERROR_ACK) CHECK(obcm_decode_errack(resp, rl, &ee) == TB_OK);
				else if (rpdf == OBCM_PDF_READ) CHECK(obcm_decode_read_resp(resp, rl, &d, out) == TB_OK);
				else if (rpdf == OBCM_PDF_WRITE) CHECK(obcm_decode_write_resp(resp, rl, &d) == TB_OK);
				else CHECK(0);
			}
		}
		free(f);
	}
	CHECK(w.sim->frames == calls && calls > 100000u);
	world_done(&w);
}

/* HW tb5-h5-default (2026-12-06): the host router answered a router-space read of ROUTER_CS_0 (request adapter 0) with
 * the header 0x04382000, i.e. adapter 7 (its NHI adapter) and the cm bit set in the route. The reply must be accepted:
 * the adapter field of a response is not compared (route, space, offset, seq and length are). */
static int hw_xfer(void *ctx, const uint8_t *req, size_t reqlen, uint8_t pdf, uint8_t *resp, size_t cap, size_t *resplen,
		   uint8_t *resp_pdf, uint32_t timeout_us)
{
	struct obcm_hdr q;
	uint32_t d = 0x201205acu;
	int n;

	(void)ctx; (void)timeout_us;
	if (pdf != OBCM_PDF_READ || obcm_decode_read_req(req, reqlen, &q) != TB_OK)
		return TB_ERR_INVAL;
	q.adapter = 7;
	q.route |= OBCM_ROUTE_CM;
	n = obcm_encode_read_resp(resp, cap, &q, &d);
	if (n < 0)
		return n;
	*resplen = (size_t)n;
	*resp_pdf = OBCM_PDF_READ;
	return TB_OK;
}

static void test_resp_adapter_hw(void)
{
	struct be b = {0, 0, 0};
	struct tb_ops ops = {0};
	struct obcm_xport xp = {NULL, hw_xfer};
	struct obcm_cfg c;
	uint32_t v = 0;

	ops.ctx = &b; ops.delay_us = b_delay;
	obcm_cfg_init(&c, &ops, &xp, 1000);
	CHECK(obcm_cfg_read(&c, 0, OBCM_SPACE_ROUTER, 0, 0, 1, &v) == TB_OK && v == 0x201205acu);
	v = 0;
	CHECK(obcm_cfg_read(&c, 1, OBCM_SPACE_ADAPTER, 3, 2, 1, &v) == TB_OK && v == 0x201205acu);
}

int main(void)
{
	test_crc();
	test_route();
	test_golden();
	test_roundtrip();
	test_decode_errors();
	test_sim_rw();
	test_faults_and_events();
	test_router_ops();
	test_fuzz();
	test_resp_adapter_hw();
	if (g_fail) { printf("test_obcm_pkt: %d failure(s)\n", g_fail); return 1; }
	puts("test_obcm_pkt ok");
	return 0;
}
