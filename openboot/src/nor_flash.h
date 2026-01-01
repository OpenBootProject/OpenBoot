/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * Access to the NVRAM region of the SPI NOR behind the Apple QSPI controller
 * (ADT arm-io/qspi, compatible qspi,qspimc). Ported from the read path of
 * uefi/OpenBootPkg/Library/OpenBootQspiLib, except the transmit side (below). This file reads: the writes of
 * phase 2 live in nor_write.c, the one write module.
 *
 * The transmit side of a read carries the command bytes and nothing else, as AppleQSPIMC's driver does
 * (txCount = the 4 command bytes, the byte count of the answer goes in the second header word). Filler
 * words for the answer are never consumed by the controller and stay in the TX FIFO, ahead of the next
 * header.
 *
 * Read only by construction: nor_xfer() sends an opcode only if the caller's list names it. This file's
 * own list, nor_op_allowed(), is the JEDEC ID read (0x9F) and the quad output read (0x6B); there is no
 * write-enable, program, erase or status-write opcode in this file, not even disabled. The one other list is
 * nor_write_op_allowed() in nor_write.c. tests/dbg_host/test_nor.c records every opcode a fake controller
 * sees. Every read is bounded to the reg range of the ADT node arm-io/qspi/spinor/anvram (compatible
 * nvram,nor), the only range this reader knows.
 */

#ifndef NOR_FLASH_H
#define NOR_FLASH_H

#include "types.h"

#define NOR_JEDEC_M5      0xC88317u
#define NOR_FLASH_SIZE    0x800000u /* 2048 sectors of 4 KiB, the part the UEFI handoff describes */
#define NOR_ADDR_SPACE    0x200000000ull /* the CPU address space of the flash, K50 */
#define NOR_READ_CHUNK    4096u

#define NOR_E_PERM    (-1)
#define NOR_E_IO      (-5)
#define NOR_E_INVAL   (-22)
#define NOR_E_TIMEOUT (-110)
#define NOR_E_VERIFY  (-74) /* read-back differs from what was written (nor_write.c) */
#define NOR_E_FIFO    (-16) /* a FIFO holds words that no transfer of ours put there, or that no transfer consumed */
#define NOR_E_WEDGED  (-108) /* an earlier transfer failed: the controller state is unknown, nothing is sent until the SoC is reset */

#define NOR_WIRE_SINGLE 1u
#define NOR_WIRE_QUAD   3u

/* Where a transfer stopped. */
#define NOR_STAGE_HEADER  0 /* writing the command word into the TX FIFO */
#define NOR_STAGE_LENGTH  1 /* writing the byte count word */
#define NOR_STAGE_COMMAND 2 /* writing the command bytes */
#define NOR_STAGE_WAIT    3 /* go written, polling for completion and draining the RX FIFO */

/* What the controller showed during the most recent transfer, for the monitor to print when a read fails.
 * fifo is P+0x20 (TX fill in bits 15:8, RX fill in bits 31:24), cirq is C+0x2C (bit 0 = complete), pirq is
 * P+0x30. fifo0 is read before the first word is written: a TX fill other than 0 there is left over from an
 * earlier transfer, and nor_xfer() refuses to start (NOR_E_FIFO, nothing sent). All zero until a transfer starts
 * (tx_total == 0). */
struct nor_diag {
    int rc;                 /* what the transfer returned */
    u32 stage;              /* NOR_STAGE_* */
    u32 flash_off;          /* flash offset of the chunk (nor_read only) */
    u32 chunk;              /* bytes asked back */
    u32 txi, tx_total;      /* command bytes written, command bytes to write */
    u32 rxi, rx_len;        /* bytes drained, bytes asked back */
    u32 spins;              /* polls of the wait loop */
    u32 fifo0, fifo, cirq, pirq;
};

struct nor_flash {
    u64 p_base, c_base;   /* the two controller windows, ADT reg 0 and reg 1 */
    u32 tx_depth, seq;
    u32 region_off, region_size; /* flash offset and size of the nvram,nor reg: the only readable bytes */
    u32 div_before, div_after;   /* C+0x64 around nor_qspi_init, for the report */
    u32 fifo_init;               /* P+0x20 before the first transfer of nor_qspi_init */
    bool wedged;                 /* a transfer failed after it started: nor_xfer() sends nothing more (NOR_E_WEDGED) */
    struct nor_diag diag;
};

/* Sets the readable region from the ADT reg pair (a flash offset, or an address in NOR_ADDR_SPACE).
 * -1 when the pair is empty, wraps or does not fit the flash. */
int nor_region_set(struct nor_flash *f, u64 reg_addr, u64 reg_size);

/* FIFO setup, the divider when nclk_hz and period_ns are non-zero (C+0x64 = ceil(period / nclk period) - 1,
 * the AppleQSPIMC formula), then the JEDEC ID read into *jedec. 0, or a NOR_E_ code. */
int nor_qspi_init(struct nor_flash *f, u32 nclk_hz, u32 period_ns, u32 *jedec);

/* Reads len bytes at off in the region. NOR_E_INVAL, and nothing sent, for any byte outside it. */
int nor_read(struct nor_flash *f, u32 off, void *buf, u32 len);

bool nor_op_allowed(u8 opcode);

/* One command on the wire, the only function that puts an opcode there. cmd (cmd_len <= 15 bytes, the opcode
 * first) goes out first, then either tx_len bytes of payload (a program; cmd_len must be a multiple of 4) or
 * rx_len bytes come back, never both. The opcode must pass allow(), else NOR_E_PERM and nothing is sent. The
 * TX side carries exactly the command bytes and the payload, as AppleQSPIMC's driver queues them (txCount =
 * Sh + payload, the count word after the header is the payload for a TX only transfer, the RX count for a read
 * with the RX bit set in the header). For nor_flash.c and nor_write.c only.
 *
 * FIFO hygiene: a transfer does not start while either FIFO holds a word (fifo0, NOR_E_FIFO, nothing sent). A
 * transfer that fails after it started (a timeout, a short answer) sets f->wedged: the controller may still be
 * inside it or hold words, so every later call returns NOR_E_WEDGED and sends nothing until the SoC is reset
 * (monitor reboot). */
int nor_xfer(struct nor_flash *f, bool (*allow)(u8), const u8 *cmd, u32 cmd_len, const u8 *tx, u32 tx_len, u8 *rx,
             u32 rx_len, u32 turnaround, u32 wire);

/* True when a P+0x20 value shows no word in the TX FIFO (bits 15:8) and none in the RX FIFO (bits 31:24). */
bool nor_fifo_clean(u32 fifo_status);

const char *nor_stage_name(u32 stage);

#endif
