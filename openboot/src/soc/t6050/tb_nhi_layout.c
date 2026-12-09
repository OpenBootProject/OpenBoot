/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* tb_nhi_layout.c: see tb_nhi_layout.h. */
#include "tb_nhi_layout.h"

uint32_t nhi_tx_desc(uint32_t h) { return NHI_TX_DESC_BASE + NHI_RING_STRIDE * h; }
uint32_t nhi_rx_desc(uint32_t h) { return NHI_RX_DESC_BASE + NHI_RING_STRIDE * h; }
uint32_t nhi_tx_ctrl(uint32_t h) { return nhi_tx_desc(h) + NHI_CTRL_OFF; }
uint32_t nhi_rx_ctrl(uint32_t h) { return nhi_rx_desc(h) + NHI_CTRL_OFF; }
uint32_t nhi_hop_count(uint32_t raw) { return raw & NHI_HOP_COUNT_MASK; }

uint32_t nhi_tx_ctrl_flags(int b30, int b29, int b28, int b27, uint32_t low27)
{
	/* one store with bit 31 */
	return NHI_CTRL_ENABLE | (b30 ? NHI_TX_FLAG_B30 : 0) | (b29 ? NHI_TX_FLAG_B29 : 0) |
	       (b28 ? NHI_TX_FLAG_B28 : 0) | (b27 ? NHI_TX_FLAG_B27 : 0) | (low27 & NHI_TX_FLAG_LOW_MASK);
}

uint32_t nhi_rx_ctrl_flags(void) { return NHI_CTRL_ENABLE; }

uint32_t nhi_rx_ctrl_flags_raw(int raw) { return NHI_CTRL_ENABLE | (raw ? NHI_RX_FLAG_RAW : 0); }

uint32_t nhi_rx_ctrl_pdf(uint16_t sof, uint16_t eof) { return ((uint32_t)sof << 16) | eof; }

uint32_t nhi_rx_size_word(uint16_t entries, uint32_t frame)
{
	return (uint32_t)entries | ((frame & 0xfffu) << 16);
}

uint32_t nhi_tx_index_word(uint16_t prod, uint16_t cons) { return ((uint32_t)prod << 16) | cons; }

uint32_t nhi_tx_shared_buffer(uint32_t h, uint32_t n)
{
	uint32_t k, rest;

	if (h >= n)
		return 0;
	if (h == 0)
		return NHI_SB_RING0;
	/* k = number of rings (after ring 0) that get 40. For 12 rings k = 5 is PROVEN by the
	 * 2/40/5 result; the general rule for k is INFERRED: as many as fit in the rest pool,
	 * leaving at least one ring for the remainder. */
	k = NHI_SB_REST_POOL / NHI_SB_HB;
	if (k > n - 1)
		k = n - 1;
	if (h <= k)
		return NHI_SB_HB;
	rest = (NHI_SB_REST_POOL - NHI_SB_HB * k) / (n - 1 - k);
	return rest;
}

int nhi_irq_ack_words(uint32_t h, int is_rx, uint32_t n, struct nhi_irq_words *out)
{
	uint32_t lo = 0;

	if (!out || n > NHI_MAX_RINGS || h >= n)
		return TB_ERR_INVAL;
	if (!is_rx) {
		lo = 1u << h;                       /* TX h -> bit h */
	} else {
		lo = 1u << (n + h);                 /* RX h -> bit N+h (always < 24 for N <= 12) */
		if (2 * n + h < 32)
			lo |= 1u << (2 * n + h);    /* NE bit; bits >= 32 are not representable (UNKNOWN) */
	}
	out->lo = lo;
	out->hi = 0;                                /* width UNKNOWN: never sign-extend */
	return TB_OK;
}

uint32_t nhi_irq_enable_bit(uint32_t h, int is_rx)
{
	if (h >= NHI_MAX_RINGS)
		return 0;
	return 1u << (is_rx ? NHI_MAX_RINGS + h : h);
}

uint32_t nhi_irq_throttle_off(uint32_t h, int is_rx)
{
	if (h >= NHI_MAX_RINGS)
		return 0;
	return (is_rx ? NHI_IRQ_RX_THROTTLE : NHI_IRQ_TX_THROTTLE) + 4 * h;
}

int nhi_aic_index(uint32_t h, int is_rx, uint32_t n)
{
	if (n > NHI_MAX_RINGS || h >= n)
		return -1;
	return (int)(is_rx ? h : n + h);
}

int nhi_dma_check(uint64_t addr, uint64_t len, uint64_t page)
{
	uint64_t last;

	if (len == 0 || page == 0 || (page & (page - 1)) || addr + len < addr)
		return NHI_DMA_ERR_ARG;
	if ((addr & (NHI_DMA_ALIGN - 1)) || (len & (NHI_DMA_ALIGN - 1)))
		return NHI_DMA_ERR_ALIGN;
	last = addr + len - 1;
	if ((addr / page) != (last / page))
		return NHI_DMA_ERR_CROSS;
	return NHI_DMA_OK;
}

int nhi_ring_stop(const struct tb_ops *ops, uint64_t base, int is_rx, uint32_t h)
{
	uint64_t ctrl;
	uint32_t v;

	if (!ops || h >= NHI_MAX_RINGS)
		return TB_ERR_INVAL;
	ctrl = base + (is_rx ? nhi_rx_ctrl(h) : nhi_tx_ctrl(h));
	v = ops->read32(ops->ctx, ctrl + NHI_CTRL_FLAGS);
	ops->write32(ops->ctx, ctrl + NHI_CTRL_FLAGS, v & ~NHI_CTRL_ENABLE); /* TransmitRing::stop */
	return ops->poll32(ops->ctx, ctrl + (is_rx ? NHI_RX_CTRL_STATUS : NHI_CTRL_STATUS), NHI_CTRL_DISABLE_DONE,
			   NHI_CTRL_DISABLE_DONE, NHI_STOP_TIMEOUT_US);
}
