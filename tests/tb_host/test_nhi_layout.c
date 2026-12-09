/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
// TB_SOURCES: tb_nhi_layout.c
/* Golden values are written by hand from the observed behaviour of the reference system, not produced by the code. */
#include <stdio.h>
#include <stdlib.h>
#include "tb_nhi_layout.h"

static int bad;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); bad++; } } while (0)

/* The macOS function, written out only to show that we differ from it: 32-bit shifts mod 32 and a
 * sign extension to 64 bits (WARNING, statusMaskForRing). */
static uint64_t macos_status_mask(uint32_t h, int rx, uint32_t n)
{
	uint32_t m = rx ? ((1u << ((h + 2 * n) & 31)) | (1u << ((n + h) & 31))) : (1u << (h & 31));
	return (uint64_t)(int64_t)(int32_t)m;
}

struct fake { uint32_t ctrl0, status; int polls; uint32_t last_timeout; uint64_t last_poll; };
static uint64_t g_ctrl;
static uint32_t f_read(void *c, uint64_t a) { struct fake *f = c; return a == g_ctrl ? f->ctrl0 : f->status; }
static void f_write(void *c, uint64_t a, uint32_t v) { struct fake *f = c; if (a == g_ctrl) f->ctrl0 = v; }
static int f_poll(void *c, uint64_t a, uint32_t m, uint32_t w, uint32_t t)
{
	struct fake *f = c;
	f->polls++; f->last_timeout = t; f->last_poll = a;
	return (f_read(c, a) & m) == w ? TB_OK : TB_ERR_TIMEOUT;
}

int main(void)
{
	struct nhi_irq_words w;
	uint32_t h, sum;
	struct fake f = { 0x80000123u, 0, 0, 0, 0 };
	struct tb_ops ops = { &f, f_read, f_write, f_poll, NULL, NULL, NULL, NULL };

	/* ring register offsets */
	CHECK(nhi_tx_desc(0) == 0x10000 && nhi_tx_desc(1) == 0x14000 && nhi_tx_desc(11) == 0x3c000);
	CHECK(nhi_rx_desc(0) == 0x80000 && nhi_rx_desc(1) == 0x84000 && nhi_rx_desc(11) == 0xac000);
	CHECK(nhi_tx_ctrl(0) == 0x10010 && nhi_tx_ctrl(2) == 0x18010);
	CHECK(nhi_rx_ctrl(0) == 0x80010 && nhi_rx_ctrl(3) == 0x8c010);
	CHECK(nhi_hop_count(0xfffff80c) == 0x00c);   /* mask 0x7ff */

	/* control words */
	CHECK(nhi_tx_ctrl_flags(0, 0, 0, 0, 0) == 0x80000000u);   /* bit 31 always in the same store */
	CHECK(nhi_tx_ctrl_flags(1, 1, 1, 1, 0xffffffffu) == 0xffffffffu);
	CHECK(nhi_tx_ctrl_flags(1, 0, 0, 1, 0x123) == (0x80000000u | 0x40000000u | 0x08000000u | 0x123));
	CHECK(nhi_tx_ctrl_flags(0, 0, 0, 0, 0xf8000000u) == 0x80000000u); /* low27 is masked to 26:0 */
	CHECK(nhi_rx_ctrl_flags() == 0x80000000u);
	CHECK(nhi_rx_ctrl_flags_raw(0) == 0x80000000u);          /* same as nhi_rx_ctrl_flags() */
	CHECK(nhi_rx_ctrl_flags_raw(1) == 0xc0000000u);          /* bit 30 raw, bit 31 in the same store */
	CHECK(nhi_rx_ctrl_flags_raw(7) == 0xc0000000u);          /* any non-zero means raw */
	CHECK(nhi_rx_ctrl_pdf(0x0123, 0x4567) == 0x01234567u);
	CHECK(nhi_rx_size_word(0x40, 0x1000) == 0x00000040u);     /* frame & 0xfff */
	CHECK(nhi_rx_size_word(0x40, 0x0fff) == 0x0fff0040u);
	CHECK(nhi_tx_index_word(0x0003, 0x0001) == 0x00030001u);

	/* TX ctrl+4 = 2 / 40 / 5 for 12 rings */
	CHECK(nhi_tx_shared_buffer(0, 12) == 2);
	for (h = 1; h <= 5; h++) CHECK(nhi_tx_shared_buffer(h, 12) == 40);
	for (h = 6; h <= 11; h++) CHECK(nhi_tx_shared_buffer(h, 12) == 5);
	CHECK(nhi_tx_shared_buffer(12, 12) == 0);
	sum = 0; for (h = 0; h < 12; h++) sum += nhi_tx_shared_buffer(h, 12);
	CHECK(sum == 2 + 200 + 30 && sum <= NHI_SB_POOL);

	/* interrupt status: TX h -> bit h */
	for (h = 0; h < 12; h++) {
		CHECK(nhi_irq_ack_words(h, 0, 12, &w) == TB_OK && w.lo == (1u << h) && w.hi == 0);
	}
	/* RX h -> bit 12+h, NE bit 24+h only while < 32 (h = 0..7) */
	CHECK(nhi_irq_ack_words(0, 1, 12, &w) == TB_OK && w.lo == ((1u << 12) | (1u << 24)) && w.hi == 0);
	CHECK(nhi_irq_ack_words(7, 1, 12, &w) == TB_OK && w.lo == ((1u << 19) | (1u << 31)) && w.hi == 0);
	/* statusMaskForRing is NOT reproduced: RX h >= 8 must not touch TX bits 0..3 */
	for (h = 8; h < 12; h++) {
		uint64_t m = macos_status_mask(h, 1, 12);
		CHECK((uint32_t)m & 0xfu);                              /* macOS wrapped into TX bits ... */
		CHECK(nhi_irq_ack_words(h, 1, 12, &w) == TB_OK);
		CHECK(w.lo == (1u << (12 + h)));                        /* ... we set only N+h */
		CHECK((w.lo & 0xfu) == 0 && w.hi == 0);
	}
	/* RX h = 7: macOS sign extension gives hi = 0xffffffff; we write 0 */
	CHECK((macos_status_mask(7, 1, 12) >> 32) == 0xffffffffu);
	CHECK(nhi_irq_ack_words(7, 1, 12, &w) == TB_OK && w.hi == 0);
	/* no ring ever produces a nonzero hi word, and TX/RX bit sets are disjoint */
	for (h = 0; h < 12; h++) {
		struct nhi_irq_words t, r;
		nhi_irq_ack_words(h, 0, 12, &t); nhi_irq_ack_words(h, 1, 12, &r);
		CHECK(r.hi == 0 && t.hi == 0 && (t.lo & r.lo) == 0);
	}
	CHECK(nhi_irq_ack_words(12, 0, 12, &w) == TB_ERR_INVAL);
	CHECK(nhi_irq_ack_words(0, 0, 13, &w) == TB_ERR_INVAL);

	/* enable word, throttles, AIC index */
	CHECK(nhi_irq_enable_bit(3, 0) == (1u << 3) && nhi_irq_enable_bit(3, 1) == (1u << 15));
	CHECK(nhi_irq_enable_bit(12, 0) == 0);
	CHECK(nhi_irq_throttle_off(0, 0) == 0xd004c && nhi_irq_throttle_off(2, 0) == 0xd0054);
	CHECK(nhi_irq_throttle_off(0, 1) == 0xd007c && nhi_irq_throttle_off(11, 1) == 0xd007c + 44);
	CHECK(nhi_aic_index(5, 1, 12) == 5 && nhi_aic_index(5, 0, 12) == 17 && nhi_aic_index(12, 1, 12) == -1);

	/* DMA validator */
	CHECK(nhi_dma_check(0x1000, 0x40, 0x4000) == NHI_DMA_OK);
	CHECK(nhi_dma_check(0x3fc0, 0x40, 0x4000) == NHI_DMA_OK);       /* ends exactly at page end */
	CHECK(nhi_dma_check(0x3fc0, 0x50, 0x4000) == NHI_DMA_ERR_CROSS);
	CHECK(nhi_dma_check(0x1008, 0x40, 0x4000) == NHI_DMA_ERR_ALIGN);
	CHECK(nhi_dma_check(0x1000, 0x48, 0x4000) == NHI_DMA_ERR_ALIGN);
	CHECK(nhi_dma_check(0x1000, 0, 0x4000) == NHI_DMA_ERR_ARG);
	CHECK(nhi_dma_check(0x1000, 0x40, 0x3000) == NHI_DMA_ERR_ARG);
	CHECK(nhi_dma_check(0xfffffffffffffff0ull, 0x20, 0x4000) == NHI_DMA_ERR_ARG);
	CHECK(nhi_dma_check(0x0, 0x4000, 0x4000) == NHI_DMA_OK);
	CHECK(nhi_dma_check(0x0, 0x4010, 0x4000) == NHI_DMA_ERR_CROSS);

	/* ring stop: clears bit 31 only, then bounded 100 ms poll for disable-done */
	g_ctrl = 0x2a9f00000ull + 0x10010;
	f.status = 1;
	CHECK(nhi_ring_stop(&ops, 0x2a9f00000ull, 0, 0) == TB_OK);
	CHECK(f.ctrl0 == 0x00000123u && f.polls == 1 && f.last_timeout == 100000);
	f.status = 0; f.ctrl0 = 0x80000000u;
	CHECK(nhi_ring_stop(&ops, 0x2a9f00000ull, 0, 0) == TB_ERR_TIMEOUT);
	CHECK(nhi_ring_stop(&ops, 0x2a9f00000ull, 0, 12) == TB_ERR_INVAL);
	CHECK(f.last_poll == 0x2a9f00000ull + 0x10010 + 0xc);   /* TX: disable-done at ctrl+0xc (TransmitRingGenericACIO::waitForRingDisableDone) */
	/* RX: disable-done at ctrl+0x8 (ReceiveRingGenericACIO::waitForRingDisableDone reads ctrl+8 bit 0; HW: ctrl+0xc never set, every tb off) */
	g_ctrl = 0x2a9f00000ull + 0x80010;
	f.status = 1; f.ctrl0 = 0xc0000000u; f.polls = 0;
	CHECK(nhi_ring_stop(&ops, 0x2a9f00000ull, 1, 0) == TB_OK);
	CHECK(f.ctrl0 == 0x40000000u && f.polls == 1 && f.last_timeout == 100000 && f.last_poll == 0x2a9f00000ull + 0x80010 + 0x8);

	if (bad) return 1;
	puts("nhi_layout ok");
	return 0;
}
