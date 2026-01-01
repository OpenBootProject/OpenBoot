/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

#include "nor_flash.h"

#ifdef DBG_HOST
u32 nor_host_rd32(u64 addr);
void nor_host_wr32(u64 addr, u32 val);
#define RD(a)     nor_host_rd32(a)
#define WR(a, v)  nor_host_wr32((a), (v))
#define UDELAY(n) ((void)(n))
#else
#include "utils.h"
#define RD(a)     read32(a)
#define WR(a, v)  write32((a), (v))
#define UDELAY(n) udelay(n)
#endif

/* AppleQSPIMC register layout as OpenBootQspiLib uses it: "P" window (ADT reg 0) and "C" window (reg 1) */
#define P_TX_FIFO     0x18
#define P_RX_FIFO     0x1C
#define P_FIFO_STATUS 0x20
#define P_FIFO_CONFIG 0x24
#define P_IRQ_STATUS  0x30
#define C_CONTROL     0x00
#define C_IRQ_STATUS  0x2C
#define C_FIFO_DEPTHS 0x38
#define C_CLOCK_DIV   0x64

#define C_COMPLETE    1u
#define XFER_RX       (1u << 3)
#define XFER_FLAGS    ((1u << 4) | (1u << 5))
#define TX_FILL(s)    (((s) >> 8) & 0xFF)
#define RX_FILL(s)    (((s) >> 24) & 0xFF)
#define XFER_LOOPS    1000000
#define FIFO_LOOPS    100000

#define OP_JEDEC_ID   0x9F
#define OP_QUAD_READ  0x6B /* output read, 3 address bytes, 8 dummy clocks */

bool nor_op_allowed(u8 opcode)
{
    return opcode == OP_JEDEC_ID || opcode == OP_QUAD_READ;
}

bool nor_fifo_clean(u32 fifo_status)
{
    return !TX_FILL(fifo_status) && !RX_FILL(fifo_status);
}

static int put_word(const struct nor_flash *f, u32 v)
{
    for (u32 i = 0; i < FIFO_LOOPS; i++) {
        if (TX_FILL(RD(f->p_base + P_FIFO_STATUS)) < f->tx_depth) {
            WR(f->p_base + P_TX_FIFO, v);
            return 0;
        }
        UDELAY(1);
    }
    return NOR_E_TIMEOUT;
}

/* The transmit side carries the command bytes, then the payload of a TX only transfer, and nothing else. For a
 * read only the command is clocked out, and the controller takes just those words from the TX FIFO; anything
 * more stays queued ahead of the next transfer's header and breaks it. (The first version also queued one zero
 * byte per answer byte: a 3 byte JEDEC read is one word either way and worked, a read of bank 0 happened to
 * pass, the read of bank 1 found the leftover words first.) */
static u32 tx_word(const u8 *cmd, u32 cmd_len, const u8 *tx, u32 tx_len, u32 at)
{
    u32 total = cmd_len + tx_len, v = 0, n = total - at < 4 ? total - at : 4;

    for (u32 i = 0; i < n; i++) {
        u32 j = at + i;

        v |= (u32)(j < cmd_len ? cmd[j] : tx[j - cmd_len]) << (i * 8);
    }
    return v;
}

static void drain_rx(const struct nor_flash *f, u8 *rx, u32 rx_len, u32 *rxi, u32 *status)
{
    while (*rxi < rx_len && RX_FILL(*status)) {
        u32 v = RD(f->p_base + P_RX_FIFO), n = rx_len - *rxi < 4 ? rx_len - *rxi : 4;

        for (u32 i = 0; i < n; i++)
            rx[*rxi + i] = (u8)(v >> (i * 8));
        *rxi += n;
        *status = RD(f->p_base + P_FIFO_STATUS);
    }
}

static void diag_note(struct nor_flash *f, int rc, u32 stage, u32 txi, u32 rxi, u32 spins)
{
    struct nor_diag *d = &f->diag;

    d->rc = rc;
    d->stage = stage;
    d->txi = txi;
    d->rxi = rxi;
    d->spins = spins;
    d->fifo = RD(f->p_base + P_FIFO_STATUS);
    d->cirq = RD(f->c_base + C_IRQ_STATUS);
    d->pirq = RD(f->p_base + P_IRQ_STATUS);
}

const char *nor_stage_name(u32 stage)
{
    switch (stage) {
        case NOR_STAGE_HEADER:
            return "tx-header";
        case NOR_STAGE_LENGTH:
            return "tx-length";
        case NOR_STAGE_COMMAND:
            return "tx-command";
        case NOR_STAGE_WAIT:
            return "wait";
    }
    return "?";
}

int nor_xfer(struct nor_flash *f, bool (*allow)(u8), const u8 *cmd, u32 cmd_len, const u8 *tx, u32 tx_len, u8 *rx,
             u32 rx_len, u32 turnaround, u32 wire)
{
    u32 total = cmd_len + tx_len, txi = 0, rxi = 0, st, stage = NOR_STAGE_HEADER;
    int rc;

    if (!cmd || !cmd_len || cmd_len > 15 || turnaround > 255 || (rx_len && tx_len) || (rx_len && !rx) ||
        (tx_len && (!tx || (cmd_len & 3))) || !f->tx_depth)
        return NOR_E_INVAL;
    if (!allow || !allow(cmd[0]))
        return NOR_E_PERM;
    if (f->wedged)
        return NOR_E_WEDGED; /* an earlier transfer failed: the diag still holds its numbers, nothing is sent */

    f->diag = (struct nor_diag){.chunk = rx_len, .tx_total = total, .rx_len = rx_len,
                                .fifo0 = RD(f->p_base + P_FIFO_STATUS)};
    if (!nor_fifo_clean(f->diag.fifo0)) { /* words left by an earlier transfer would be taken for this one's header */
        diag_note(f, NOR_E_FIFO, NOR_STAGE_HEADER, 0, 0, 0);
        return NOR_E_FIFO;
    }
    rc = put_word(f, cmd_len << 16 | turnaround << 24 | (f->seq & 0xF) << 12 | XFER_FLAGS | wire |
                         (rx_len ? XFER_RX : 0));
    f->seq = (f->seq + 1) & 0xF;
    if (!rc) {
        stage = NOR_STAGE_LENGTH;
        rc = put_word(f, rx_len ? rx_len : tx_len);
    }
    stage = rc ? stage : NOR_STAGE_COMMAND;
    while (!rc && txi < total && TX_FILL(RD(f->p_base + P_FIFO_STATUS)) < f->tx_depth) {
        rc = put_word(f, tx_word(cmd, cmd_len, tx, tx_len, txi));
        txi += total - txi < 4 ? total - txi : 4;
    }
    if (rc) {
        diag_note(f, rc, stage, txi, 0, 0);
        f->wedged = true;
        return rc;
    }

    WR(f->c_base + C_CONTROL, 1);
    for (u32 spin = 0; spin < XFER_LOOPS; spin++) {
        st = RD(f->p_base + P_FIFO_STATUS);
        drain_rx(f, rx, rx_len, &rxi, &st);
        while (txi < total && TX_FILL(st) < f->tx_depth) {
            WR(f->p_base + P_TX_FIFO, tx_word(cmd, cmd_len, tx, tx_len, txi));
            txi += total - txi < 4 ? total - txi : 4;
            st = RD(f->p_base + P_FIFO_STATUS);
        }
        if (RD(f->c_base + C_IRQ_STATUS) & C_COMPLETE) {
            st = RD(f->p_base + P_FIFO_STATUS);
            drain_rx(f, rx, rx_len, &rxi, &st);
            diag_note(f, 0, NOR_STAGE_WAIT, txi, rxi, spin + 1);
            WR(f->c_base + C_IRQ_STATUS, RD(f->c_base + C_IRQ_STATUS));
            WR(f->p_base + P_IRQ_STATUS, RD(f->p_base + P_IRQ_STATUS));
            if (txi == total && rxi == rx_len)
                return 0;
            f->diag.rc = NOR_E_IO;
            f->wedged = true;
            return NOR_E_IO;
        }
    }
    diag_note(f, NOR_E_TIMEOUT, NOR_STAGE_WAIT, txi, rxi, XFER_LOOPS);
    f->wedged = true;
    return NOR_E_TIMEOUT;
}

int nor_region_set(struct nor_flash *f, u64 reg_addr, u64 reg_size)
{
    u64 off = reg_addr >= NOR_ADDR_SPACE ? reg_addr - NOR_ADDR_SPACE : reg_addr;

    f->region_off = f->region_size = 0;
    if (!reg_size || off >= NOR_FLASH_SIZE || reg_size > NOR_FLASH_SIZE - off)
        return -1;
    f->region_off = (u32)off;
    f->region_size = (u32)reg_size;
    return 0;
}

int nor_qspi_init(struct nor_flash *f, u32 nclk_hz, u32 period_ns, u32 *jedec)
{
    u8 id[3];
    int rc;

    f->tx_depth = RD(f->c_base + C_FIFO_DEPTHS) & 0xFF;
    if (f->tx_depth < 4 || f->tx_depth > 64)
        return NOR_E_IO;
    WR(f->p_base + P_FIFO_CONFIG, ((f->tx_depth >> 1) << 8) | 1);
    f->fifo_init = RD(f->p_base + P_FIFO_STATUS);
    f->div_before = f->div_after = RD(f->c_base + C_CLOCK_DIV);
    if (nclk_hz && period_ns) {
        u64 nclk_period = (1000000000ull + nclk_hz - 1) / nclk_hz;
        u64 div = (period_ns + nclk_period - 1) / nclk_period - 1;

        if (div < 1 || div > 255)
            return NOR_E_INVAL;
        WR(f->c_base + C_CLOCK_DIV, (u32)div);
        f->div_after = RD(f->c_base + C_CLOCK_DIV);
    }
    WR(f->c_base + C_IRQ_STATUS, RD(f->c_base + C_IRQ_STATUS));
    WR(f->p_base + P_IRQ_STATUS, RD(f->p_base + P_IRQ_STATUS));
    f->seq = 0;
    rc = nor_xfer(f, nor_op_allowed, (const u8[]){OP_JEDEC_ID}, 1, NULL, 0, id, 3, 0, NOR_WIRE_SINGLE);
    if (rc)
        return rc;
    *jedec = (u32)id[0] << 16 | (u32)id[1] << 8 | id[2];
    return 0;
}

int nor_read(struct nor_flash *f, u32 off, void *buf, u32 len)
{
    u8 *out = buf;

    if (!f->region_size || off > f->region_size || len > f->region_size - off || (len && !buf))
        return NOR_E_INVAL;
    while (len) {
        u32 chunk = len < NOR_READ_CHUNK ? len : NOR_READ_CHUNK, addr = f->region_off + off;
        u8 cmd[4] = {OP_QUAD_READ, (u8)(addr >> 16), (u8)(addr >> 8), (u8)addr};
        int rc = nor_xfer(f, nor_op_allowed, cmd, 4, NULL, 0, out, chunk, 8, NOR_WIRE_QUAD);

        f->diag.flash_off = addr;
        if (rc)
            return rc;
        out += chunk;
        off += chunk;
        len -= chunk;
    }
    return 0;
}
