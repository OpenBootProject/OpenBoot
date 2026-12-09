/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
#include "obtb_ring0.h"
#include "obcm_pkt.h"

static void st32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)v;
	p[1] = (uint8_t)(v >> 8);
	p[2] = (uint8_t)(v >> 16);
	p[3] = (uint8_t)(v >> 24);
}

uint32_t obtb_ring0_tx_ctrl(void) { return nhi_tx_ctrl_flags(1, 0, 0, 0, 0); }
uint32_t obtb_ring0_rx_ctrl(void) { return nhi_rx_ctrl_flags_raw(1); }

int obtb_ring0_build(uint8_t *page, uint64_t iova)
{
	struct obcm_hdr h = {0, OBCM_SPACE_ROUTER, 0, 0, 1, 0};
	uint8_t *txd = page + OBTB_R0_TXD, *rxd = page + OBTB_R0_RXD;
	uint64_t b = iova + OBTB_R0_TXB;
	unsigned i;
	int n;

	n = obcm_encode_read_req(page + OBTB_R0_TXB, OBTB_R0_FRAME, &h);
	if (n <= 0 || n > (int)OBTB_R0_FRAME)
		return n <= 0 ? n : -1;
	st32(txd + 0, (uint32_t)b);
	st32(txd + 4, (uint32_t)(b >> 32));
	/* length, EOF pdf 1 (bits 15:12), SOF pdf 1 (bits 19:16), POSTED | INTERRUPT */
	st32(txd + 8, (uint32_t)n | (1u << 12) | (1u << 16) | OBTB_R0_D_POSTED | OBTB_R0_D_INTERRUPT);
	for (i = 0; i < OBTB_R0_NRX; i++) {
		b = iova + OBTB_R0_RXB + (uint64_t)i * OBTB_R0_FRAME;
		st32(rxd + 16 * i + 0, (uint32_t)b);
		st32(rxd + 16 * i + 4, (uint32_t)(b >> 32));
		st32(rxd + 16 * i + 8, OBTB_R0_D_POSTED | OBTB_R0_D_INTERRUPT);
	}
	return n;
}

unsigned obtb_ring0_start_plan(uint64_t iova, struct obtb_reg_write *w, unsigned cap)
{
	uint32_t rx = nhi_rx_desc(0), rxc = nhi_rx_ctrl(0), tx = nhi_tx_desc(0), txc = nhi_tx_ctrl(0);
	uint64_t rxd = iova + OBTB_R0_RXD, txd = iova + OBTB_R0_TXD;
	struct obtb_reg_write p[13];
	unsigned n = 0, i;

	p[n].off = rx + NHI_DESC_DVA_LO; p[n++].val = (uint32_t)rxd;
	p[n].off = rx + NHI_DESC_DVA_HI; p[n++].val = (uint32_t)(rxd >> 32);
	p[n].off = rx + NHI_DESC_INDEX; p[n++].val = 0;
	p[n].off = rx + NHI_DESC_SIZE; p[n++].val = nhi_rx_size_word(OBTB_R0_NENT, OBTB_R0_FRAME);
	p[n].off = rxc + NHI_CTRL_ALLOC; p[n++].val = nhi_rx_ctrl_pdf(0xffff, 0xffff);
	p[n].off = rxc + NHI_CTRL_FLAGS; p[n++].val = obtb_ring0_rx_ctrl();
	p[n].off = rx + NHI_DESC_INDEX; p[n++].val = OBTB_R0_NRX; /* consumer index: descriptors 0..NRX-1 are receive buffers */
	p[n].off = tx + NHI_DESC_DVA_LO; p[n++].val = (uint32_t)txd;
	p[n].off = tx + NHI_DESC_DVA_HI; p[n++].val = (uint32_t)(txd >> 32);
	p[n].off = tx + NHI_DESC_INDEX; p[n++].val = 0;
	p[n].off = tx + NHI_DESC_SIZE; p[n++].val = OBTB_R0_NENT;
	p[n].off = txc + NHI_CTRL_ALLOC; p[n++].val = nhi_tx_shared_buffer(0, NHI_MAX_RINGS);
	p[n].off = txc + NHI_CTRL_FLAGS; p[n++].val = obtb_ring0_tx_ctrl();
	if (cap < n)
		return 0;
	for (i = 0; i < n; i++)
		w[i] = p[i];
	return n;
}

struct obtb_reg_write obtb_ring0_send(void)
{
	struct obtb_reg_write w;

	w.off = nhi_tx_desc(0) + NHI_DESC_INDEX;
	w.val = nhi_tx_index_word(1, 0);
	return w;
}

unsigned obtb_ring0_clear_plan(struct obtb_reg_write *w, unsigned cap)
{
	static const uint32_t r[3] = {NHI_DESC_DVA_LO, NHI_DESC_DVA_HI, NHI_DESC_SIZE};
	unsigned i;

	if (cap < 6)
		return 0;
	for (i = 0; i < 3; i++) {
		w[i].off = nhi_tx_desc(0) + r[i];
		w[i].val = 0;
		w[3 + i].off = nhi_rx_desc(0) + r[i];
		w[3 + i].val = 0;
	}
	return 6;
}

int obtb_ring0_tx_done(uint32_t idx) { return (idx & 0xffffu) == 1u; }

int obtb_ring0_rx_done(uint32_t w2, unsigned *len)
{
	unsigned n = w2 & 0xfffu;

	if (!(w2 & OBTB_R0_D_DONE))
		return 0;
	*len = n > OBTB_R0_FRAME ? OBTB_R0_FRAME : n;
	return 1;
}

int obtb_ring0_decode(const uint8_t *page, unsigned len, uint16_t *vid, uint16_t *did)
{
	struct obcm_hdr h;
	uint32_t d[OBCM_MAX_DWORDS];
	int r;

	if (len > OBTB_R0_FRAME)
		len = OBTB_R0_FRAME;
	r = obcm_decode_read_resp(page + OBTB_R0_RXB, len, &h, d);
	if (r)
		return r;
	*vid = (uint16_t)(d[0] & 0xffffu);
	*did = (uint16_t)(d[0] >> 16);
	return 0;
}

uint64_t obtb_dart_table_pte(uint64_t pa) { return ((pa >> 4) & 0x3ffffffc00ull) | 1u; }
uint64_t obtb_dart_leaf_pte(uint64_t pa) { return (0xfffull << 40) | obtb_dart_table_pte(pa); }
uint32_t obtb_dart_ttbr(uint64_t l0) { return (uint32_t)(((l0 >> 14) << 2) | 1u); }

unsigned obtb_dart_index(uint64_t iova, int level)
{
	static const unsigned sh[3] = {36, 25, 14};

	return level >= 0 && level < 3 ? (unsigned)((iova >> sh[level]) & 0x7ffu) : 0;
}

int obtb_dart_ok(uint64_t iova, uint64_t l0, uint64_t l1, uint64_t l2)
{
	uint64_t m = OBTB_R0_PAGE - 1;

	if ((iova | l0 | l1 | l2) & m)
		return 0;
	if ((iova >> 40) < 1 || (iova >> 42))
		return 0;
	return !(l0 >> 44) && !(l1 >> 44) && !(l2 >> 44);
}

void obtb_dart_fill(uint64_t *t0, uint64_t *t1, uint64_t *t2, uint64_t l1_pa, uint64_t l2_pa, uint64_t iova)
{
	t0[obtb_dart_index(iova, 0)] = obtb_dart_table_pte(l1_pa);
	t1[obtb_dart_index(iova, 1)] = obtb_dart_table_pte(l2_pa);
	t2[obtb_dart_index(iova, 2)] = obtb_dart_leaf_pte(iova);
}
