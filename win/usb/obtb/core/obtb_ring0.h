/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* obtb_ring0: NHI ring 0 (control ring) and the router-0 config read as pure logic; host-tested by tests/tb_host/test_obtb_ring0.c.
 * The glue maps one 16 KiB DMA page and three DART table pages and writes what this computes.
 *
 * Layout and order are those of tbmon `tb ring0` (HW PASS tb5-deep-8..10, tb5-h5-default, port 2): one identity DART table
 * (IOVA = PA) for streams 0x0 (TX) and 0x10 (RX); 8 entries, 256-byte frames; RX ring 0 first, then TX ring 0; both control
 * words start with ENABLE | bit 30 (raw) = 0xC0000000; without bit 30 the TX descriptor completes and no reply comes
 * (tb5-deep-6/7). PDF masks 0xffff / 0xffff; interrupts stay off. The request is a read of router config space dword 0
 * at route 0; the reply (20 bytes with CRC) carries vid 0x05ac, did 0x2012 in dword 0.
 */
#ifndef OBTB_RING0_H
#define OBTB_RING0_H

#include <stdint.h>
#include "tb_nhi_layout.h"

#ifdef __cplusplus
extern "C" {
#endif

/* The DMA page. */
#define OBTB_R0_PAGE 0x4000u
#define OBTB_R0_NENT 8u
#define OBTB_R0_FRAME 256u
#define OBTB_R0_TXD 0x000u /* TX descriptor 0 */
#define OBTB_R0_RXD 0x100u /* RX descriptors 0..NRX-1, 16 bytes each */
#define OBTB_R0_TXB 0x200u /* request frame */
#define OBTB_R0_RXB 0x400u /* receive buffers, OBTB_R0_FRAME each */
#define OBTB_R0_NRX 4u

/* Descriptor word 2 bits. */
#define OBTB_R0_D_POSTED 0x00400000u    /* 0x4 << 20 */
#define OBTB_R0_D_INTERRUPT 0x00800000u /* 0x8 << 20 */
#define OBTB_R0_D_DONE 0x00200000u      /* RX: bit 21 completed */

struct obtb_reg_write {
	uint32_t off; /* offset in the NHI row */
	uint32_t val;
};

/* Ring control words of the control ring: TX 0xC0000000, RX 0xC0000000. */
uint32_t obtb_ring0_tx_ctrl(void);
uint32_t obtb_ring0_rx_ctrl(void);

/* Build the page: the router-0 read request at TXB, TX descriptor 0 for it, RX descriptors 0..NRX-1 for the receive
 * buffers. page must hold OBTB_R0_PAGE bytes and be zeroed by the caller; iova is the page's device address.
 * Returns the request length (16) or a negative code. */
int obtb_ring0_build(uint8_t *page, uint64_t iova);

/* The ring start writes, in order (RX ring 0, then TX ring 0). Returns the count (13) or 0 when cap is too small. */
unsigned obtb_ring0_start_plan(uint64_t iova, struct obtb_reg_write *w, unsigned cap);
/* The doorbell: TX producer index 1. */
struct obtb_reg_write obtb_ring0_send(void);
/* The descriptor clears of the teardown, after both rings stopped (6 writes). Returns the count or 0. */
unsigned obtb_ring0_clear_plan(struct obtb_reg_write *w, unsigned cap);

int obtb_ring0_tx_done(uint32_t tx_index_word);              /* consumer index reached 1 */
int obtb_ring0_rx_done(uint32_t rx_desc_w2, unsigned *len);  /* bit 21; *len = length, clipped to the frame */
/* Decode the reply in the page's first receive buffer. 0 and vid / did, or a negative OBCM_ERR_* code. */
int obtb_ring0_decode(const uint8_t *page, unsigned len, uint16_t *vid, uint16_t *did);

/* ---- DART (dart-acio row): identity mapping of one 16 KiB page, three table levels ---- */
#define OBTB_DART_ERR 0x40u
#define OBTB_DART_TLB 0x80u        /* write 0x100 | sid; bit 31 busy */
#define OBTB_DART_TLB_BUSY 0x80000000u
#define OBTB_DART_ENS 0xc00u       /* + 4 * (sid / 32), bit sid % 32 */
#define OBTB_DART_TCR 0x1000u      /* + 4 * sid */
#define OBTB_DART_TTBR 0x1400u     /* + 4 * sid */
#define OBTB_DART_TCR_ON 0x9u
#define OBTB_DART_SID_TX 0x0u
#define OBTB_DART_SID_RX 0x10u

uint64_t obtb_dart_table_pte(uint64_t pa); /* next-level table entry */
uint64_t obtb_dart_leaf_pte(uint64_t pa);  /* page entry */
uint32_t obtb_dart_ttbr(uint64_t l0_pa);   /* TTBR word: valid | (l0 >> 14) << 2 */
unsigned obtb_dart_index(uint64_t iova, int level); /* level 0: bits 46:36, 1: 35:25, 2: 24:14 */
/* The IOVA window that the identity map accepts: 1 TiB <= iova < 4 TiB, tables below 16 TiB, all 16 KiB aligned. */
int obtb_dart_ok(uint64_t iova, uint64_t l0, uint64_t l1, uint64_t l2);
/* Fill the three (zeroed) table pages for the identity map of iova. */
void obtb_dart_fill(uint64_t *t0, uint64_t *t1, uint64_t *t2, uint64_t l1_pa, uint64_t l2_pa, uint64_t iova);

#ifdef __cplusplus
}
#endif

#endif
