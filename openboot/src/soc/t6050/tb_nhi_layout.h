/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* tb_nhi_layout.h: Apple ACIO NHI register layout, control-word packing, interrupt status split and
 * DMA buffer rule. Pure logic; the only hardware access (ring stop) goes through the ops table.
 *
 * Source of every constant: observed behaviour of the reference system (macOS). Labels: PROVEN / INFERRED / UNKNOWN.
 *
 * PERFORMANCE: nothing here polls in steady state. The only wait is the ring
 * stop handshake (bring-up / teardown step), bounded to 100 ms; its alternative event is the
 * ring interrupt, which the NHI does not raise for disable-done (UNKNOWN), hence the poll.
 */
#ifndef TBCORE_NHI_LAYOUT_H
#define TBCORE_NHI_LAYOUT_H

#include <stdint.h>
#include "../../tbcore/tbcore_ops.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- register map, offsets relative to the NHI window ---- */
#define NHI_HOP_COUNT        0x00000u  /* PROVEN: poweredStart  reads layout */
#define NHI_HOP_COUNT_MASK   0x7ffu    /* PROVEN: macOS masks 0x7ff (Linux 0x3ff); M5 value UNKNOWN until read */
#define NHI_TX_DESC_BASE     0x10000u  /* PROVEN: layout constants {0,4,0x10000,0x10010} */
#define NHI_RX_DESC_BASE     0x80000u  /* PROVEN: ReceiveRing::start */
#define NHI_RING_STRIDE      0x4000u   /* PROVEN: layout[0x28] stride, initWithNHI */
#define NHI_CTRL_OFF         0x10u     /* PROVEN: ctrl = desc + 0x10 */

/* ring descriptor registers, offset inside the ring's desc block */
#define NHI_DESC_DVA_LO      0x0u      /* PROVEN: TransmitRing::start */
#define NHI_DESC_DVA_HI      0x4u      /* PROVEN: same */
#define NHI_DESC_INDEX       0x8u      /* PROVEN: TX cons(15:0)/prod(31:16), RX cons(15:0) */
#define NHI_DESC_SIZE        0xcu      /* PROVEN: TX entries; RX size | frame<<16 (ReceiveRing::startDMA */
#define NHI_DESC_PROD16      0xau      /* PROVEN: 16-bit producer write, TX when config flag bit0 clear (writeProducerIndexInternal */

/* ring control registers, offset relative to ctrl base (desc + 0x10) */
#define NHI_CTRL_FLAGS       0x0u      /* PROVEN: bit31 ENABLE */
#define NHI_CTRL_ALLOC       0x4u      /* PROVEN: TX shared-buffer entries (configureSharedBuffer, RX PDF masks (setPDFBitmasks */
#define NHI_CTRL_STATUS      0xcu      /* PROVEN: bit0 disable-done of a TX ring (TransmitRingGenericACIO::waitForRingDisableDone) */
#define NHI_RX_CTRL_STATUS   0x8u      /* PROVEN: bit0 disable-done of an RX ring (ReceiveRingGenericACIO::waitForRingDisableDone reads ctrl+8; HW: ctrl+0xc never sets) */
#define NHI_CTRL_ENABLE     0x80000000u /* PROVEN: `flags | 0x80000000` in TransmitRing::start */
#define NHI_CTRL_DISABLE_DONE 0x1u     /* PROVEN: same */
#define NHI_TX_FLAG_B30      0x40000000u /* PROVEN position, source = controller getter 0x1f8 (meaning UNKNOWN) */
#define NHI_RX_FLAG_RAW      0x40000000u /* RX ctrl+0 bit 30 (receive-queue getter 0x1d8), raw like Linux RING_FLAG_RAW; the macOS control path sets it on TX (B30) and RX: ring 0 gets replies only with both (HW tb5-deep-6..9) */
#define NHI_TX_FLAG_B29      0x20000000u /* PROVEN position, getter 0x208 */
#define NHI_TX_FLAG_B28      0x10000000u /* PROVEN position, getter 0x1e8 */
#define NHI_TX_FLAG_B27      0x08000000u /* PROVEN position, getter 0x1d8 */
#define NHI_TX_FLAG_LOW_MASK 0x07ffffffu /* PROVEN: bits 26:0 <- (getter 0x1c8 >> 8) */

/* ring stop handshake: clear ENABLE then poll disable-done */
#define NHI_STOP_TIMEOUT_US  100000u   /* PROVEN: poll timeout 100 ms, IODelay 10 us */

/* ---- ring counts ---- */
#define NHI_MAX_RINGS        12u       /* INFERRED = 12: enableInterrupt refuses h >= 12, 24 ring AIC lines */

/* ---- interrupt block ---- */
#define NHI_IRQ_STATUS_LO    0xd0000u  /* PROVEN written by handleDedicatedInterrupt; W1C is INFERRED (never read back) */
#define NHI_IRQ_STATUS_HI    0xd0004u  /* PROVEN written; width and meaning UNKNOWN (macOS warns about it) */
#define NHI_IRQ_ENABLE       0xd0010u  /* PROVEN: RMW, TX h -> bit h, RX h -> bit 12+h */
#define NHI_IRQ_RX_VACANCY   0xd0040u  /* PROVEN: plain write `vacancy << 4h` in 32 bit; not modelled here (wraps for h >= 8, UNKNOWN intent) */
#define NHI_IRQ_TX_THROTTLE  0xd004cu  /* PROVEN: + 4*h, bits 15:0 interval */
#define NHI_IRQ_RX_THROTTLE  0xd007cu  /* PROVEN: + 4*h = 0xd004c + 4*(12+h) */
#define NHI_THROTTLE_DEFAULT 8u        /* PROVEN: 0x3b9aca / tbips default 0x77359 (NHIGenericACIO::start; unit 2.048 us is INFERRED */

/* ---- TX shared buffer pool ---- */
#define NHI_SB_POOL          0xe8u     /* PROVEN: allocateSharedBuffer */
#define NHI_SB_RING0         2u        /* PROVEN: ring 0 gets 2 */
#define NHI_SB_HB            0x28u     /* PROVEN: tb_hb_sb default 40 for rings 1..k */
#define NHI_SB_REST_POOL     0xe6u     /* PROVEN: the rest split (0xe6 - 40k)/n */

/* ---- DMA buffer rule ---- */
#define NHI_DMA_ALIGN        16u       /* PROVEN: address and length multiple of 16 */
#define NHI_DMA_PAGE_16K     0x4000u   /* PROVEN as macOS kernel page; whether the hardware needs it is UNKNOWN (INFERRED safe choice) */
enum {
	NHI_DMA_OK = 0,
	NHI_DMA_ERR_ARG = -16,   /* zero length, bad page size or address overflow */
	NHI_DMA_ERR_ALIGN = -17, /* address or length not a multiple of 16 */
	NHI_DMA_ERR_CROSS = -18  /* buffer crosses a page boundary */
};

/* ---- offsets ---- */
uint32_t nhi_tx_desc(uint32_t h);   /* base of TX ring h desc regs */
uint32_t nhi_rx_desc(uint32_t h);
uint32_t nhi_tx_ctrl(uint32_t h);   /* base of TX ring h control regs */
uint32_t nhi_rx_ctrl(uint32_t h);
uint32_t nhi_hop_count(uint32_t raw_reg0); /* raw & 0x7ff */

/* ---- control-word packing ---- */
/* TX ctrl+0 in ONE store, bit31 included. b30..b27 are the four controller flags, low27 = getter>>8. */
uint32_t nhi_tx_ctrl_flags(int b30, int b29, int b28, int b27, uint32_t low27);
uint32_t nhi_rx_ctrl_flags(void);                      /* RX ctrl+0: ENABLE only */
uint32_t nhi_rx_ctrl_flags_raw(int raw);               /* RX ctrl+0: ENABLE, plus bit 30 when raw != 0 */
uint32_t nhi_rx_ctrl_pdf(uint16_t sof_mask, uint16_t eof_mask); /* (sof<<16)|eof */
uint32_t nhi_rx_size_word(uint16_t entries, uint32_t frame_size); /* size | (frame & 0xfff)<<16 */
uint32_t nhi_tx_index_word(uint16_t prod, uint16_t cons);       /* prod<<16 | cons */
/* TX shared-buffer entries for ring h of n_rings; returns 0 for h >= n_rings. */
uint32_t nhi_tx_shared_buffer(uint32_t h, uint32_t n_rings);

/* ---- interrupt status split ---- */
struct nhi_irq_words { uint32_t lo, hi; };
/* Ack words (W1C) for one ring's own bits. TX h -> bit h. RX h -> bit N+h, plus the NE bit 2N+h
 * only if it fits in the low word. Never wraps (macOS statusMaskForRing does: not reproduced).
 * hi is always 0 (width UNKNOWN). Returns TB_ERR_INVAL if h >= n_rings or n_rings > 12. */
int nhi_irq_ack_words(uint32_t h, int is_rx, uint32_t n_rings, struct nhi_irq_words *out);
/* IRQ_ENABLE bit: TX h -> h, RX h -> 12+h; TB_ERR_INVAL (as negative) not representable, so
 * returns 0 for h >= 12 (no bit). */
uint32_t nhi_irq_enable_bit(uint32_t h, int is_rx);
uint32_t nhi_irq_throttle_off(uint32_t h, int is_rx);   /* register offset, 0 if h >= 12 */
/* AIC line index inside the 25-entry interrupts property: RX h -> h, TX h -> N+h, parity -> 24;
 * -1 if h >= n_rings. */
int nhi_aic_index(uint32_t h, int is_rx, uint32_t n_rings);

/* ---- DMA ---- */
/* Validate a frame buffer for in-place DMA. page_size must be a power of two. */
int nhi_dma_check(uint64_t addr, uint64_t len, uint64_t page_size);

/* ---- ring stop (teardown step, bounded poll) ---- */
/* RMW ctrl+0 &= 0x7fffffff, then poll bit0 == 1 of ctrl+0xc (TX) or ctrl+0x8 (RX) for up to NHI_STOP_TIMEOUT_US.
 * `nhi_base` is the NHI window address. Returns TB_OK or TB_ERR_TIMEOUT. */
int nhi_ring_stop(const struct tb_ops *ops, uint64_t nhi_base, int is_rx, uint32_t h);

#ifdef __cplusplus
}
#endif
#endif /* TBCORE_NHI_LAYOUT_H */
