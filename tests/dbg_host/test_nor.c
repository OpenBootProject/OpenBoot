// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* The read-only NOR reader (nor_flash.c) against a fake QSPI controller: only JEDEC ID and quad read
 * opcodes ever reach the flash, and a read outside the nvram,nor reg range sends nothing. */
#include <string.h>
#include "dbg_test.h"
#include "nor_flash.h"
#include "nor_write.h"

#define P_BASE  0x505118000ULL
#define C_BASE  0x505118800ULL
#define DEPTH   16
#define FLASH   NOR_FLASH_SIZE
#define REGION  0x700000u
#define RSIZE   0xc0000u

static uint8_t flash[FLASH];
static uint32_t preg[0x20], creg[0x20];
static uint32_t q[DEPTH], qn; /* the TX FIFO */
static uint32_t dropped;      /* words written while the TX FIFO was full */
static int running, hang, short_rx;
static uint32_t rx_popped, rx_words;
static uint8_t rx_data[8192];
static uint8_t ops[65536];
static uint32_t nops;
static uint32_t cmd_count[256];
static uint32_t xfer_addr[64], xfer_len[64], nxfer; /* every 0x6B transfer: flash address and byte count */

/* The write side of the fake: a TX only transfer streams in through the TX FIFO (the controller takes words as
 * the driver feeds them), then the flash command runs. The flash obeys the real rules: nothing is erased or
 * programmed without WEL, a program can only clear bits and wraps inside its page, WIP shows while busy. */
static int tx_active, wel_never, wip_stuck, prog_drop, dead;
static uint32_t tx_need, tx_got, busy_polls, busy;
static uint8_t tx_buf[1024], wel;
static uint32_t wr_lo, wr_hi;                 /* the flash window the test allows writes in */
static uint32_t n_erase, n_prog, erase_at[512], prog_at[1024], prog_n[1024];
static uint32_t outside, ignored, bad_prog, bad_op, prog_stop; /* prog_stop: power is lost after this many programs, 0 = never */
/* Faults, each keyed to the n-th program (1 based) or erase: the chip ignores every command but RDSR while it is busy
 * (busy_ignored counts them); torn_prog: power is lost inside that program after torn_bytes bytes; prog_wrong: that
 * program clears byte 0 of its page too (success reported, wrong bits); stale_prog: a word is left in the TX FIFO
 * after it (the TX count convention off by one); hang_prog: the controller never completes the next transfer;
 * slow_prog: that program keeps the chip busy for slow_busy status reads; erase_noop_from: erases from the n-th on
 * are accepted and change nothing (a protected area); stick_erase: that erase keeps the chip busy far past the wait
 * (the controller is fine, the chip is not); stale_rx: the RX FIFO shows a word that nobody asked for. */
static uint32_t busy_ignored, torn_prog, torn_bytes, prog_wrong, stale_prog, hang_prog, slow_prog, slow_busy, erase_noop_from,
    stick_erase;
static int stale_rx;

/* The controller as AppleQSPIMC's driver feeds it: a header word, a byte count word and the command bytes
 * (Sh of them, rounded up to words) are taken from the TX FIFO when go is written. Whatever else sits in the
 * FIFO stays there; a header found at the head that is not valid makes a transfer that returns nothing. */
static void exec_tx(void)
{
    uint8_t op = tx_buf[0];
    uint32_t addr = tx_buf[1] << 16 | tx_buf[2] << 8 | tx_buf[3];

    if (nops < sizeof ops)
        ops[nops++] = op;
    cmd_count[op]++;
    if (dead)
        return;
    if (busy) { /* a busy chip takes RDSR only (that one is an RX transfer, see decode) */
        busy_ignored++;
        return;
    }
    if (op == 0x06) {
        wel = wel_never ? 0 : 1;
    } else if (op == 0x20) {
        if (tx_need != 4)
            bad_prog++;
        if (!wel) {
            ignored++;
            return;
        }
        if (addr < wr_lo || addr >= wr_hi)
            outside++;
        else if (!wip_stuck && !(erase_noop_from && n_erase + 1 >= erase_noop_from))
            memset(flash + (addr & ~0xFFFu), 0xFF, 0x1000);
        if (n_erase < 512)
            erase_at[n_erase] = addr;
        busy = stick_erase == n_erase + 1 ? 100000 : busy_polls;
        n_erase++;
        wel = 0;
    } else if (op == 0x02) {
        uint32_t n = tx_need - 4, nth = n_prog + 1;

        if (tx_need <= 4 || n > 256 || (addr & 0xFF) + n > 256)
            bad_prog++;
        if (!wel) {
            ignored++;
            return;
        }
        if (addr < wr_lo || addr + n > wr_hi)
            outside++;
        else if (!prog_drop) {
            uint32_t take = torn_prog == nth && torn_bytes < n ? torn_bytes : n;

            for (uint32_t i = 0; i < take; i++)
                flash[addr + i] &= tx_buf[4 + i];
            if (prog_wrong == nth)
                flash[addr] = 0;
        }
        if (n_prog < 1024)
            prog_at[n_prog] = addr, prog_n[n_prog] = n;
        n_prog++;
        wel = 0;
        busy = slow_prog == nth ? slow_busy : busy_polls;
        if (prog_stop && n_prog >= prog_stop)
            dead = 1; /* power lost: this program happened, nothing after it does */
        if (torn_prog == nth)
            dead = 1; /* power lost inside this program */
        if (hang_prog == nth)
            hang = 1;
        if (stale_prog == nth && qn < DEPTH)
            q[qn++] = 0xA5A5A5A5u;
    } else {
        bad_op++;
    }
}

/* The controller takes up to four words from the TX FIFO each time the driver looks at the status. */
static void consume_tx(void)
{
    for (int n = 0; tx_active && qn && n < 4; n++) {
        for (int i = 0; i < 4; i++) {
            if (tx_got * 4 + i < sizeof tx_buf)
                tx_buf[tx_got * 4 + i] = q[0] >> (i * 8);
        }
        tx_got++;
        memmove(q, q + 1, (qn - 1) * sizeof q[0]);
        qn--;
        if (tx_got * 4 >= tx_need) {
            tx_active = 0;
            exec_tx();
        }
    }
}

/* The controller as AppleQSPIMC's driver feeds it: a header word, a byte count word and the command bytes
 * (Sh of them, rounded up to words) are taken from the TX FIFO when go is written. Whatever else sits in the
 * FIFO stays there; a header found at the head that is not valid makes a transfer that returns nothing. A
 * header without the RX bit is a TX only transfer: the count word is the payload after the command bytes. */
static void decode(void)
{
    uint32_t hdr = q[0], payload = q[1], sh = hdr >> 16 & 0xF, wire = hdr & 3, words = (sh + 3) / 4, used = 2 + words;
    uint8_t cmd[16] = {0};
    uint32_t addr;

    rx_popped = rx_words = 0;
    memset(rx_data, 0, sizeof rx_data);
    if (qn < 2 || !sh || !wire) {
        return; /* garbage at the head: the transfer returns nothing */
    }
    if (!(hdr & 8)) {
        memmove(q, q + 2, (qn - 2) * sizeof q[0]);
        qn -= 2;
        tx_need = sh + payload;
        tx_got = 0;
        tx_active = 1;
        memset(tx_buf, 0, sizeof tx_buf);
        consume_tx();
        return;
    }
    if (qn < used)
        return;
    for (uint32_t i = 0; i < sh; i++)
        cmd[i] = q[2 + i / 4] >> (i % 4 * 8);
    memmove(q, q + used, (qn - used) * sizeof q[0]);
    qn -= used;
    if (nops < sizeof ops)
        ops[nops++] = cmd[0];
    cmd_count[cmd[0]]++;
    rx_words = (payload + 3) / 4 - (short_rx ? 1 : 0);
    if (cmd[0] == 0x9F) {
        rx_data[0] = 0xC8, rx_data[1] = 0x83, rx_data[2] = 0x17;
    } else if (cmd[0] == 0x6B) {
        addr = cmd[1] << 16 | cmd[2] << 8 | cmd[3];
        if (busy)
        { /* a busy chip does not answer a read: the bus floats, and 0xFF is the worst case for a blank claim */
            busy_ignored++;
            memset(rx_data, 0xFF, payload < sizeof rx_data ? payload : sizeof rx_data);
        } else
            memcpy(rx_data, flash + addr, payload);
        if (nxfer < 64)
            xfer_addr[nxfer] = addr, xfer_len[nxfer] = payload;
        nxfer++;
    } else if (cmd[0] == 0x05) {
        rx_data[0] = (wel ? 2 : 0) | (busy ? 1 : 0);
        if (busy && !wip_stuck)
            busy--;
    } else {
        bad_op++;
    }
}

uint32_t nor_host_rd32(uint64_t a)
{
    uint64_t base = a >= C_BASE ? C_BASE : P_BASE;
    uint32_t off = a - base;

    if (base == P_BASE) {
        if (off == 0x20) { /* FIFO status */
            consume_tx();
            uint32_t rx = running ? (rx_words - rx_popped > DEPTH ? DEPTH : rx_words - rx_popped) : stale_rx ? 1 : 0;

            return qn << 8 | rx << 24;
        }
        if (off == 0x1C) { /* RX FIFO */
            uint32_t v = 0;

            for (int i = 0; i < 4; i++)
                v |= (uint32_t)rx_data[rx_popped * 4 + i] << (i * 8);
            rx_popped++;
            return v;
        }
        return preg[off / 4];
    }
    if (off == 0x38)
        return DEPTH;
    if (off == 0x2C) {
        consume_tx();
        return running && !hang && !tx_active && rx_popped == rx_words ? 1 : 0;
    }
    return creg[off / 4];
}

void nor_host_wr32(uint64_t a, uint32_t v)
{
    uint64_t base = a >= C_BASE ? C_BASE : P_BASE;
    uint32_t off = a - base;

    if (base == P_BASE) {
        if (off == 0x18) {
            if (qn < DEPTH)
                q[qn++] = v;
            else
                dropped++;
        } else {
            preg[off / 4] = v;
        }
        return;
    }
    if (off == 0x00 && v == 1) {
        running = 1;
        decode();
    } else if (off == 0x2C) { /* the transfer is acknowledged */
        running = 0;
    } else {
        creg[off / 4] = v;
    }
}

static void fresh(struct nor_flash *f)
{
    memset(f, 0, sizeof *f);
    memset(preg, 0, sizeof preg);
    memset(creg, 0, sizeof creg);
    for (uint32_t i = 0; i < FLASH; i++)
        flash[i] = (uint8_t)(i * 7 + (i >> 8));
    f->p_base = P_BASE;
    f->c_base = C_BASE;
    qn = dropped = running = hang = short_rx = 0;
    nops = nxfer = 0;
    tx_active = wel_never = wip_stuck = prog_drop = dead = 0;
    wel = busy = 0;
    busy_polls = 2;
    wr_lo = REGION, wr_hi = REGION + RSIZE;
    n_erase = n_prog = outside = ignored = bad_prog = bad_op = prog_stop = 0;
    busy_ignored = torn_prog = torn_bytes = prog_wrong = stale_prog = hang_prog = slow_prog = slow_busy = erase_noop_from = stick_erase = 0;
    stale_rx = 0;
    memset(cmd_count, 0, sizeof cmd_count);
    CHECK_EQ(nor_region_set(f, 0x200000000ULL + REGION, RSIZE), 0);
}

TEST(region_from_the_reg_pair)
{
    struct nor_flash f;

    CHECK_EQ(nor_region_set(&f, 0x200700000ULL, 0xc0000), 0); /* CPU address form */
    CHECK_EQ(f.region_off, REGION);
    CHECK_EQ(f.region_size, RSIZE);
    CHECK_EQ(nor_region_set(&f, 0x700000, 0xc0000), 0); /* flash offset form, as the ADT carries it */
    CHECK_EQ(f.region_off, REGION);
    CHECK_EQ(nor_region_set(&f, 0x700000, 0), -1);
    CHECK_EQ(f.region_size, 0);
    CHECK_EQ(nor_region_set(&f, 0x700000, 0x100001), -1); /* runs past the 8 MiB flash */
    CHECK_EQ(nor_region_set(&f, 0x800000, 1), -1);
    CHECK_EQ(nor_region_set(&f, 0xFFFFFFFFFFFFFFF0ULL, 0x20), -1);
    CHECK_EQ(nor_region_set(&f, 0x200800000ULL, 0x1000), -1);
}

TEST(init_reads_the_jedec_id_and_programs_the_divider)
{
    struct nor_flash f;
    uint32_t jedec = 0;

    fresh(&f);
    creg[0x64 / 4] = 0;
    CHECK_EQ(nor_qspi_init(&f, 405000000, 25, &jedec), 0);
    CHECK_EQ(jedec, NOR_JEDEC_M5);
    CHECK_EQ(f.tx_depth, DEPTH);
    CHECK_EQ(f.div_before, 0);
    CHECK_EQ(f.div_after, 8); /* ceil(25 / ceil(1e9 / 405e6)) - 1 */
    CHECK_EQ(preg[0x24 / 4], (DEPTH / 2) << 8 | 1);
    CHECK_EQ(nops, 1);
    CHECK_EQ(ops[0], 0x9F);

    fresh(&f);
    creg[0x64 / 4] = 0x55;
    CHECK_EQ(nor_qspi_init(&f, 0, 0, &jedec), 0); /* no clocks from the ADT: the divider is left alone */
    CHECK_EQ(f.div_after, 0x55);
    CHECK_EQ(nor_qspi_init(&f, 405000000, 2, &jedec), NOR_E_INVAL); /* a divider of 0 */
}

TEST(reads_match_the_flash_across_chunks)
{
    struct nor_flash f;
    static uint8_t buf[9000];
    uint32_t jedec;

    fresh(&f);
    CHECK_EQ(nor_qspi_init(&f, 405000000, 25, &jedec), 0);
    CHECK_EQ(nor_read(&f, 0, buf, 32), 0);
    CHECK_MEM(buf, flash + REGION, 32);
    CHECK_EQ(nor_read(&f, 100, buf, sizeof buf), 0); /* three chunks, the last one short */
    CHECK_MEM(buf, flash + REGION + 100, sizeof buf);
    CHECK_EQ(nor_read(&f, 0x10000, buf, 0x1000), 0);
    CHECK_MEM(buf, flash + REGION + 0x10000, 0x1000);
    CHECK_EQ(nor_read(&f, RSIZE - 3, buf, 3), 0); /* the last bytes of the region */
    CHECK_MEM(buf, flash + REGION + RSIZE - 3, 3);
}

TEST(a_read_outside_the_region_is_refused_and_sends_nothing)
{
    struct nor_flash f;
    static uint8_t buf[0x1000];
    uint32_t jedec, before;

    fresh(&f);
    CHECK_EQ(nor_qspi_init(&f, 405000000, 25, &jedec), 0);
    before = nops;

    CHECK_EQ(nor_read(&f, RSIZE, buf, 1), NOR_E_INVAL);           /* first byte past the end */
    CHECK_EQ(nor_read(&f, RSIZE - 4, buf, 8), NOR_E_INVAL);       /* straddles the end */
    CHECK_EQ(nor_read(&f, 0, buf, RSIZE + 1), NOR_E_INVAL);       /* longer than the region */
    CHECK_EQ(nor_read(&f, 0xFFFFFFF0u, buf, 0x20), NOR_E_INVAL);  /* offset + length wraps */
    CHECK_EQ(nor_read(&f, 0xFFFFFFFFu, buf, 1), NOR_E_INVAL);
    CHECK_EQ(nor_read(&f, RSIZE + 1, buf, 0), NOR_E_INVAL);       /* even empty, past the end */
    CHECK_EQ(nor_read(&f, 0, NULL, 4), NOR_E_INVAL);
    CHECK_EQ(nops, before);
    CHECK_EQ(nor_read(&f, RSIZE, buf, 0), 0); /* empty at the very end: nothing to read, nothing sent */
    CHECK_EQ(nops, before);

    /* a reader with no region reads nothing at all */
    f.region_size = 0;
    CHECK_EQ(nor_read(&f, 0, buf, 1), NOR_E_INVAL);
    CHECK_EQ(nops, before);
}

TEST(only_read_opcodes_reach_the_flash)
{
    static const uint8_t writes[] = {0x01, 0x02, 0x04, 0x06, 0x20, 0x32, 0x42, 0x44, 0x50, 0x52, 0x60, 0xC7, 0xD8, 0x31, 0x38};
    struct nor_flash f;
    static uint8_t buf[0x3000];
    uint32_t jedec;

    CHECK(nor_op_allowed(0x9F));
    CHECK(nor_op_allowed(0x6B));
    for (unsigned i = 0; i < sizeof writes; i++)
        CHECK(!nor_op_allowed(writes[i]));
    for (int op = 0; op < 256; op++)
        CHECK(nor_op_allowed(op) == (op == 0x9F || op == 0x6B));

    fresh(&f);
    CHECK_EQ(nor_qspi_init(&f, 405000000, 25, &jedec), 0);
    for (int i = 0; i < 5; i++)
        CHECK_EQ(nor_read(&f, i * 0x2000, buf, sizeof buf), 0);
    CHECK(nops > 1);
    for (uint32_t i = 0; i < nops; i++)
        CHECK(ops[i] == 0x9F || ops[i] == 0x6B);
    CHECK_EQ(cmd_count[0x9F], 1);
    CHECK_EQ(cmd_count[0x6B], nops - 1);
}

/* The hardware failure of 2026-11-07: JEDEC ID and the first bank header read fine, the next read found the
 * zero filler of the first one at the head of the TX FIFO. Every transfer must leave the FIFO empty. */
TEST(a_transfer_leaves_the_tx_fifo_empty)
{
    struct nor_flash f;
    static uint8_t hdr[32], buf[0x2000];
    uint32_t jedec;

    fresh(&f);
    CHECK_EQ(nor_qspi_init(&f, 405000000, 25, &jedec), 0);
    CHECK_EQ(qn, 0);
    CHECK_EQ(f.fifo_init, 0);
    for (uint32_t bank = 0; bank < 12; bank++) { /* the nvram probe: 32 bytes of each of the 12 banks */
        CHECK_EQ(nor_read(&f, bank * 0x10000, hdr, sizeof hdr), 0);
        CHECK_MEM(hdr, flash + REGION + bank * 0x10000, sizeof hdr);
        CHECK_EQ(qn, 0);
    }
    CHECK_EQ(nor_read(&f, 0x70000, buf, 0x2000), 0); /* then a bank at once, in two chunks */
    CHECK_MEM(buf, flash + REGION + 0x70000, 0x2000);
    CHECK_EQ(qn, 0);
    CHECK_EQ(dropped, 0);
    CHECK_EQ(f.diag.rc, 0);
}

TEST(a_read_is_cut_into_chunks_of_4096)
{
    struct nor_flash f;
    static uint8_t buf[9000];
    uint32_t jedec;

    fresh(&f);
    CHECK_EQ(nor_qspi_init(&f, 405000000, 25, &jedec), 0);
    CHECK_EQ(nor_read(&f, 100, buf, 9000), 0);
    CHECK_EQ(nxfer, 3);
    CHECK_EQ(xfer_addr[0], REGION + 100);
    CHECK_EQ(xfer_len[0], 4096);
    CHECK_EQ(xfer_addr[1], REGION + 100 + 4096);
    CHECK_EQ(xfer_len[1], 4096);
    CHECK_EQ(xfer_addr[2], REGION + 100 + 8192);
    CHECK_EQ(xfer_len[2], 808);

    nxfer = 0;
    CHECK_EQ(nor_read(&f, 0x10000, buf, 4096), 0); /* exactly one chunk */
    CHECK_EQ(nxfer, 1);
    CHECK_EQ(xfer_len[0], 4096);
    nxfer = 0;
    CHECK_EQ(nor_read(&f, 0x10000, buf, 4097), 0); /* one byte over */
    CHECK_EQ(nxfer, 2);
    CHECK_EQ(xfer_len[1], 1);
    nxfer = 0;
    CHECK_EQ(nor_read(&f, 0, buf, 0), 0); /* nothing */
    CHECK_EQ(nxfer, 0);
}

TEST(a_failed_read_leaves_the_controller_state_in_diag)
{
    struct nor_flash f;
    static uint8_t buf[64];
    uint32_t jedec;

    fresh(&f);
    CHECK_EQ(nor_qspi_init(&f, 405000000, 25, &jedec), 0);

    /* leftover words from an earlier transfer fill the TX FIFO: the transfer does not start */
    qn = DEPTH;
    CHECK_EQ(nor_read(&f, 0x10000, buf, 32), NOR_E_FIFO);
    CHECK_EQ(f.diag.rc, NOR_E_FIFO);
    CHECK_EQ(f.diag.stage, NOR_STAGE_HEADER);
    CHECK_EQ(f.diag.flash_off, REGION + 0x10000);
    CHECK_EQ(f.diag.chunk, 32);
    CHECK_EQ(f.diag.tx_total, 4);
    CHECK_EQ(f.diag.txi, 0);
    CHECK_EQ(f.diag.fifo0 >> 8 & 0xFF, DEPTH);
    CHECK_EQ(f.diag.fifo >> 8 & 0xFF, DEPTH);
    CHECK_STR(nor_stage_name(f.diag.stage), "tx-header");

    /* the controller never completes */
    fresh(&f);
    CHECK_EQ(nor_qspi_init(&f, 405000000, 25, &jedec), 0);
    hang = 1;
    CHECK_EQ(nor_read(&f, 0x20000, buf, 32), NOR_E_TIMEOUT);
    CHECK_EQ(f.diag.stage, NOR_STAGE_WAIT);
    CHECK_EQ(f.diag.spins, 1000000);
    CHECK_EQ(f.diag.txi, 4);
    CHECK_EQ(f.diag.rxi, 32);
    CHECK_EQ(f.diag.flash_off, REGION + 0x20000);
    CHECK_STR(nor_stage_name(f.diag.stage), "wait");

    /* it completes but the answer is a word short */
    fresh(&f);
    CHECK_EQ(nor_qspi_init(&f, 405000000, 25, &jedec), 0);
    short_rx = 1;
    CHECK_EQ(nor_read(&f, 0, buf, 32), NOR_E_IO);
    CHECK_EQ(f.diag.rc, NOR_E_IO);
    CHECK_EQ(f.diag.rxi, 28);
    CHECK_EQ(f.diag.rx_len, 32);
    CHECK_EQ(f.diag.txi, f.diag.tx_total);
    CHECK_EQ(f.diag.spins, 1);

    /* a transfer that failed after it started leaves the controller in an unknown state: nothing more is sent */
    short_rx = 0;
    CHECK(f.wedged);
    nops = 0;
    CHECK_EQ(nor_read(&f, 0, buf, 32), NOR_E_WEDGED);
    CHECK_EQ(nops, 0);
    CHECK_EQ(f.diag.rc, NOR_E_IO); /* the diag still says what went wrong first */

    /* a transfer that went well leaves rc 0 in diag */
    fresh(&f);
    CHECK_EQ(nor_qspi_init(&f, 405000000, 25, &jedec), 0);
    CHECK_EQ(nor_read(&f, 0, buf, 32), 0);
    CHECK_EQ(f.diag.rc, 0);
    CHECK(!f.wedged);
}

/* ---- the write path (nor_write.c): erase, program, verify, and nothing outside the span ---- */

#define BANK8 0x80000u /* bank 8 of the region: the next one after the active bank 7 */
#define BANKSZ 0x10000u

static uint8_t img[BANKSZ];

static void make_img(void)
{
    memset(img, 0xFF, sizeof img);
    memcpy(img, "3VVN", 4);
    for (uint32_t i = 4; i < 1024; i++) /* four pages from the header on */
        img[i] = (uint8_t)(i * 13 + 5);
    img[40 * 256 + 3] = 0x12; /* a page in the middle with one byte */
    img[255 * 256 + 255] = 0x34; /* the very last byte of the bank */
}

static void ready(struct nor_flash *f)
{
    uint32_t jedec;

    fresh(f);
    CHECK_EQ(nor_qspi_init(f, 405000000, 25, &jedec), 0);
    nops = 0;
    memset(cmd_count, 0, sizeof cmd_count);
    make_img();
}

TEST(write_opcodes_are_a_list_of_four_and_the_reader_does_not_get_them)
{
    for (int op = 0; op < 256; op++) {
        CHECK(nor_write_op_allowed(op) == (op == 0x06 || op == 0x05 || op == 0x20 || op == 0x02));
        CHECK(nor_op_allowed(op) == (op == 0x9F || op == 0x6B));
    }
}

#define SEAL 4u /* the "3VVN" magic, written last */

static uint32_t cmds_after(uint32_t from, uint8_t op)
{
    uint32_t n = 0;

    for (uint32_t i = from; i < nops; i++)
        n += ops[i] == op;
    return n;
}

static uint32_t last_op_index(uint8_t op)
{
    uint32_t at = 0;

    for (uint32_t i = 0; i < nops; i++)
        if (ops[i] == op)
            at = i;
    return at;
}

static bool magic_is_there(void)
{
    return !memcmp(flash + REGION + BANK8, "3VVN", 4);
}

TEST(a_span_is_erased_programmed_from_the_top_down_the_magic_last_and_verified)
{
    struct nor_flash f;
    static uint8_t snap[FLASH], back[BANKSZ];
    struct nor_wstat st;

    ready(&f);
    memcpy(snap, flash, sizeof snap);
    wr_lo = REGION + BANK8, wr_hi = REGION + BANK8 + BANKSZ; /* the fake counts any write outside this */
    CHECK_EQ(nor_write_span(&f, BANK8, img, BANKSZ, SEAL, &st), 0);
    CHECK_MEM(flash + REGION + BANK8, img, BANKSZ);
    CHECK_EQ(nor_read(&f, BANK8, back, BANKSZ), 0);
    CHECK_MEM(back, img, BANKSZ);
    CHECK_MEM(flash, snap, REGION + BANK8); /* nothing before the span ... */
    CHECK_MEM(flash + REGION + BANK8 + BANKSZ, snap + REGION + BANK8 + BANKSZ, FLASH - REGION - BANK8 - BANKSZ);

    CHECK_EQ(outside, 0);
    CHECK_EQ(ignored, 0);
    CHECK_EQ(busy_ignored, 0); /* nothing was sent to a busy chip */
    CHECK_EQ(bad_prog, 0);
    CHECK_EQ(bad_op, 0);
    CHECK_EQ(dropped, 0);
    CHECK_EQ(qn, 0);
    CHECK_EQ(n_erase, 16);
    for (uint32_t i = 0; i < 16; i++)
        CHECK_EQ(erase_at[i], REGION + BANK8 + i * 4096);
    /* the pages that are not blank, last one first, the header page without its magic, then the magic alone */
    CHECK_EQ(n_prog, 7);
    CHECK_EQ(prog_at[0], REGION + BANK8 + 255 * 256);
    CHECK_EQ(prog_at[1], REGION + BANK8 + 40 * 256);
    CHECK_EQ(prog_at[2], REGION + BANK8 + 3 * 256);
    CHECK_EQ(prog_at[3], REGION + BANK8 + 2 * 256);
    CHECK_EQ(prog_at[4], REGION + BANK8 + 1 * 256);
    CHECK_EQ(prog_at[5], REGION + BANK8);
    CHECK_EQ(prog_at[6], REGION + BANK8);
    for (uint32_t i = 0; i < n_prog; i++)
        CHECK_EQ(prog_n[i], 256);
    CHECK_EQ(st.sectors, 16);
    CHECK_EQ(st.pages, 7);
    CHECK_EQ(st.outcome, NOR_O_NONE);
    CHECK_EQ(st.rc, 0);
    CHECK(!f.wedged);
    /* every erase and program was preceded by its write enable, and only the four opcodes were used */
    CHECK_EQ(cmd_count[0x06], n_erase + n_prog);
    CHECK_EQ(cmd_count[0x20], n_erase);
    CHECK_EQ(cmd_count[0x02], n_prog);
    for (uint32_t i = 0; i < nops; i++)
        CHECK(ops[i] == 0x06 || ops[i] == 0x05 || ops[i] == 0x20 || ops[i] == 0x02 || ops[i] == 0x6B);
    CHECK_EQ(f.diag.rc, 0);
}

/* M3: the whole bank is read back and found right before the magic goes in, and sector 0 is read back after it */
TEST(the_magic_is_programmed_only_after_the_whole_span_is_verified)
{
    struct nor_flash f;
    struct nor_wstat st;
    uint32_t seal_at, prev_prog = 0;

    ready(&f);
    CHECK_EQ(nor_write_span(&f, BANK8, img, BANKSZ, SEAL, &st), 0);
    seal_at = last_op_index(0x02);
    for (uint32_t i = 0; i < seal_at; i++)
        if (ops[i] == 0x02)
            prev_prog = i;
    CHECK_EQ(cmds_after(prev_prog, 0x6B) - cmds_after(seal_at, 0x6B), 16); /* a verify of all 16 sectors in between */
    CHECK_EQ(cmds_after(seal_at, 0x6B), 1);                                /* then sector 0 once more */

    /* at the moment the last program is the only one left, the magic is still erased */
    ready(&f);
    prog_stop = 6;
    (void)nor_write_span(&f, BANK8, img, BANKSZ, SEAL, &st);
    CHECK_EQ(n_prog, 6);
    for (uint32_t i = 0; i < 4; i++)
        CHECK_EQ(flash[REGION + BANK8 + i], 0xFF);
    CHECK_MEM(flash + REGION + BANK8 + 4, img + 4, BANKSZ - 4); /* everything else is in */

    /* a seal that is not 1..256 bytes is refused, nothing is sent */
    ready(&f);
    CHECK_EQ(nor_write_span(&f, BANK8, img, BANKSZ, 0, &st), NOR_E_INVAL);
    CHECK_EQ(nor_write_span(&f, BANK8, img, BANKSZ, NOR_PAGE + 1, &st), NOR_E_INVAL);
    CHECK_EQ(nops, 0);
}

TEST(a_span_the_region_does_not_contain_or_that_is_not_in_sectors_sends_nothing)
{
    struct nor_flash f;
    struct nor_wstat st;

    ready(&f);
    CHECK_EQ(nor_write_span(&f, BANK8 + 1, img, BANKSZ, SEAL, &st), NOR_E_INVAL);          /* not sector aligned */
    CHECK_EQ(nor_write_span(&f, BANK8, img, BANKSZ - 256, SEAL, &st), NOR_E_INVAL);        /* not a whole number of sectors */
    CHECK_EQ(nor_write_span(&f, BANK8, img, 0, SEAL, &st), NOR_E_INVAL);
    CHECK_EQ(nor_write_span(&f, RSIZE, img, 0x1000, SEAL, &st), NOR_E_INVAL);              /* first sector after the region */
    CHECK_EQ(nor_write_span(&f, RSIZE - 0x1000, img, 0x2000, SEAL, &st), NOR_E_INVAL);     /* straddles the end */
    CHECK_EQ(nor_write_span(&f, 0xFFFFF000u, img, 0x2000, SEAL, &st), NOR_E_INVAL);        /* wraps */
    CHECK_EQ(nor_write_span(&f, BANK8, NULL, BANKSZ, SEAL, &st), NOR_E_INVAL);
    f.region_size = 0;
    CHECK_EQ(nor_write_span(&f, 0, img, 0x1000, SEAL, &st), NOR_E_INVAL);                  /* no region, no write */
    CHECK_EQ(nops, 0);
    CHECK_EQ(n_erase + n_prog, 0);

    ready(&f);
    CHECK_EQ(nor_write_span(&f, RSIZE - BANKSZ, img, BANKSZ, SEAL, &st), 0); /* the last bank of the region is inside */
    CHECK_EQ(outside, 0);
}

TEST(no_write_enable_means_no_erase)
{
    struct nor_flash f;
    static uint8_t snap[FLASH];
    struct nor_wstat st;

    ready(&f);
    memcpy(snap, flash, sizeof snap);
    wel_never = 1; /* the chip does not set WEL */
    CHECK_EQ(nor_write_span(&f, BANK8, img, BANKSZ, SEAL, &st), NOR_E_IO);
    CHECK_EQ(st.stage, NOR_W_WEL);
    CHECK_EQ(cmd_count[0x20], 0);
    CHECK_EQ(cmd_count[0x02], 0);
    CHECK_MEM(flash, snap, FLASH);
    CHECK_EQ(st.outcome, NOR_O_UNTOUCHED); /* nothing was changed, nothing to take back */
    CHECK(!f.wedged);                      /* the controller is fine, the chip said no */
}

/* M1 and M4: a chip that stays busy gets RDSR and nothing else. The old code sent the re-erase into the busy chip
 * (the fake now ignores it, as a real chip does) and then reported the bank as blanked. */
TEST(a_chip_that_stays_busy_ends_the_write_with_a_timeout_and_nothing_more_is_sent)
{
    struct nor_flash f;
    struct nor_wstat st;

    ready(&f);
    wip_stuck = 1;
    CHECK_EQ(nor_write_span(&f, BANK8, img, BANKSZ, SEAL, &st), NOR_E_TIMEOUT);
    CHECK_EQ(st.stage, NOR_W_ERASE);
    CHECK_EQ(cmd_count[0x02], 0);
    CHECK_EQ(n_erase, 1); /* the first sector; no second erase into a busy chip */
    CHECK_EQ(busy_ignored, 0);
    CHECK_EQ(st.sectors, 0);
    CHECK_EQ(st.outcome, NOR_O_UNKNOWN); /* it was never shown blank */
    CHECK(st.outcome != NOR_O_BLANK);
    CHECK(!f.wedged);
}

TEST(a_verify_that_fails_before_the_magic_takes_the_header_sector_back_and_reads_it)
{
    struct nor_flash f;
    struct nor_wstat st;

    ready(&f);
    prog_drop = 1; /* the chip acknowledges programs and keeps nothing */
    CHECK_EQ(nor_write_span(&f, BANK8, img, BANKSZ, SEAL, &st), NOR_E_VERIFY);
    CHECK_EQ(st.stage, NOR_W_VERIFY);
    CHECK_EQ(st.outcome, NOR_O_BLANK);
    CHECK_EQ(n_erase, 17); /* 16 sectors, then the first one again */
    CHECK_EQ(erase_at[16], REGION + BANK8);
    CHECK_EQ(n_prog, 6); /* the magic was not programmed */
    for (uint32_t i = 0; i < 4096; i++)
        CHECK_EQ(flash[REGION + BANK8 + i], 0xFF);
    CHECK_EQ(busy_ignored, 0);
}

/* M4: "blank" is a reading, not the return value of an erase. */
TEST(an_erase_the_chip_ignores_is_not_reported_as_blank)
{
    struct nor_flash f;
    struct nor_wstat st;

    ready(&f);
    prog_wrong = 2;        /* the second program reports success and leaves wrong bits */
    erase_noop_from = 17;  /* the recovery erase is accepted and changes nothing */
    CHECK_EQ(nor_write_span(&f, BANK8, img, BANKSZ, SEAL, &st), NOR_E_VERIFY);
    CHECK_EQ(n_erase, 17);
    CHECK_EQ(n_prog, 6); /* no magic */
    CHECK(st.outcome != NOR_O_BLANK);
    CHECK_EQ(st.outcome, NOR_O_UNSEALED); /* the head still holds the header page, the magic bytes are erased */
    for (uint32_t i = 0; i < 4; i++)
        CHECK_EQ(flash[REGION + BANK8 + i], 0xFF);
    CHECK(flash[REGION + BANK8 + 8] != 0xFF);

    /* the same when the header page is what went wrong and even the magic bytes are not erased: unknown */
    ready(&f);
    prog_wrong = 7;        /* the seal program leaves wrong bits */
    erase_noop_from = 17;
    CHECK_EQ(nor_write_span(&f, BANK8, img, BANKSZ, SEAL, &st), NOR_E_VERIFY);
    CHECK_EQ(st.stage, NOR_W_VERIFY);
    CHECK_EQ(n_erase, 17);
    CHECK_EQ(st.outcome, NOR_O_UNKNOWN);
    CHECK(strlen(nor_wstat_text(&st)) > 0);
    CHECK(!strstr(nor_wstat_text(&st), "reads blank"));
}

/* M4: the recovery erase of sector 0 times out with the controller fine. The chip is erasing, a read of it floats
 * (the fake returns 0xFF), and 0xFF must not be taken for a blank bank. Also after the magic went in. */
TEST(a_recovery_erase_that_stays_busy_is_not_read_back_as_blank)
{
    struct nor_flash f;
    struct nor_wstat st;

    ready(&f);
    prog_wrong = 2;    /* the verify fails, sector 0 is taken back ... */
    stick_erase = 17;  /* ... and that erase never finishes */
    CHECK_EQ(nor_write_span(&f, BANK8, img, BANKSZ, SEAL, &st), NOR_E_VERIFY);
    CHECK_EQ(n_erase, 17);
    CHECK_EQ(n_prog, 6); /* no magic */
    CHECK_EQ(st.outcome, NOR_O_UNKNOWN);
    CHECK(st.outcome != NOR_O_BLANK);
    CHECK(!strstr(nor_wstat_text(&st), "reads blank"));
    CHECK_EQ(busy_ignored, 0); /* nothing was read from, or sent to, the busy chip */
    CHECK(!f.wedged);

    ready(&f);
    slow_prog = 7;     /* the seal program (the magic is on its way in) times out ... */
    slow_busy = 100;
    stick_erase = 17;  /* ... and so does the erase that takes it back */
    CHECK_EQ(nor_write_span(&f, BANK8, img, BANKSZ, SEAL, &st), NOR_E_TIMEOUT);
    CHECK_EQ(st.stage, NOR_W_SEAL);
    CHECK_EQ(n_erase, 17);
    CHECK_EQ(st.outcome, NOR_O_UNKNOWN);
    CHECK_EQ(busy_ignored, 0);
    CHECK(!f.wedged);
}

/* M1: the seal program times out but the chip comes back idle: that is the one busy timeout that is taken back */
TEST(a_busy_timeout_of_the_magic_program_erases_the_header_sector_once_the_chip_is_idle)
{
    struct nor_flash f;
    struct nor_wstat st;

    ready(&f);
    slow_prog = 7;
    slow_busy = 100; /* busy for exactly the 100 status reads the wait takes; idle for the next one */
    CHECK_EQ(nor_write_span(&f, BANK8, img, BANKSZ, SEAL, &st), NOR_E_TIMEOUT);
    CHECK_EQ(st.stage, NOR_W_SEAL);
    CHECK_EQ(n_erase, 17);
    CHECK_EQ(erase_at[16], REGION + BANK8);
    CHECK_EQ(st.outcome, NOR_O_BLANK);
    CHECK_EQ(busy_ignored, 0);
    for (uint32_t i = 0; i < 32; i++)
        CHECK_EQ(flash[REGION + BANK8 + i], 0xFF);

    /* still busy after the wait: only RDSR goes out, nothing is erased, the state is unknown */
    ready(&f);
    slow_prog = 7;
    slow_busy = 100000;
    CHECK_EQ(nor_write_span(&f, BANK8, img, BANKSZ, SEAL, &st), NOR_E_TIMEOUT);
    CHECK_EQ(n_erase, 16);
    CHECK_EQ(busy_ignored, 0);
    CHECK_EQ(st.outcome, NOR_O_UNKNOWN);
    CHECK(!f.wedged);

    /* a busy timeout of any other program is not taken back by an erase: the magic is not there */
    ready(&f);
    slow_prog = 3;
    slow_busy = 100;
    CHECK_EQ(nor_write_span(&f, BANK8, img, BANKSZ, SEAL, &st), NOR_E_TIMEOUT);
    CHECK_EQ(n_erase, 16);
    CHECK_EQ(n_prog, 3);
    CHECK_EQ(busy_ignored, 0);
    CHECK_EQ(st.outcome, NOR_O_BLANK); /* sector 0 was erased and the header page is not in yet: read back blank */
}

/* M1: a controller-level error ends the write on the spot */
TEST(a_controller_that_hangs_inside_a_write_gets_no_re_erase_and_no_further_command)
{
    struct nor_flash f;
    struct nor_wstat st;
    static uint8_t buf[64];
    uint32_t sent;

    ready(&f);
    hang_prog = 2; /* the controller never completes the transfer after the second program */
    CHECK_EQ(nor_write_span(&f, BANK8, img, BANKSZ, SEAL, &st), NOR_E_TIMEOUT);
    CHECK_EQ(st.outcome, NOR_O_WEDGED);
    CHECK(f.wedged);
    CHECK_EQ(n_erase, 16); /* no re-erase */
    CHECK_EQ(n_prog, 2);
    CHECK_EQ(cmd_count[0x06], n_erase + n_prog);
    sent = nops;
    CHECK_EQ(nor_write_span(&f, BANK8, img, BANKSZ, SEAL, &st), NOR_E_WEDGED); /* and nothing after it */
    CHECK_EQ(st.outcome, NOR_O_WEDGED);
    CHECK_EQ(nor_read(&f, 0, buf, sizeof buf), NOR_E_WEDGED);
    CHECK_EQ(nops, sent);
    CHECK(strstr(nor_wstat_text(&st), "reboot"));
}

/* M2: the TX count convention is the code's assumption; if the controller leaves a word behind, the write stops */
TEST(a_word_left_in_the_tx_fifo_after_a_program_is_a_controller_error)
{
    struct nor_flash f;
    struct nor_wstat st;
    uint32_t sent;

    ready(&f);
    stale_prog = 1;
    CHECK_EQ(nor_write_span(&f, BANK8, img, BANKSZ, SEAL, &st), NOR_E_FIFO);
    CHECK_EQ(st.outcome, NOR_O_WEDGED);
    CHECK(f.wedged);
    CHECK_EQ(n_erase, 16); /* no re-erase behind the stale word */
    CHECK_EQ(n_prog, 1);   /* no second program */
    CHECK_EQ(cmd_count[0x06], n_erase + n_prog);
    CHECK_EQ(qn, 1);
    sent = nops;
    CHECK_EQ(nor_write_span(&f, BANK8, img, BANKSZ, SEAL, &st), NOR_E_WEDGED);
    CHECK_EQ(nops, sent);
    CHECK_EQ(qn, 1);
}

TEST(a_short_answer_to_a_status_read_ends_the_write_before_any_erase)
{
    struct nor_flash f;
    struct nor_wstat st;

    ready(&f);
    short_rx = 1;
    CHECK_EQ(nor_write_span(&f, BANK8, img, BANKSZ, SEAL, &st), NOR_E_IO);
    CHECK_EQ(st.outcome, NOR_O_WEDGED);
    CHECK_EQ(n_erase + n_prog, 0);
    CHECK_EQ(cmd_count[0x20], 0);
    CHECK_EQ(cmd_count[0x02], 0);
}

/* M2: a transfer does not start on top of words that are already in a FIFO */
TEST(a_transfer_does_not_start_while_a_fifo_holds_a_word)
{
    struct nor_flash f;
    struct nor_wstat st;
    static uint8_t buf[32];

    ready(&f);
    qn = 1; /* a word from an earlier transfer */
    CHECK_EQ(nor_read(&f, 0, buf, sizeof buf), NOR_E_FIFO);
    CHECK_EQ(nops, 0);
    CHECK_EQ(qn, 1);
    CHECK_EQ(dropped, 0);
    CHECK_EQ(f.diag.rc, NOR_E_FIFO);
    CHECK_EQ(f.diag.stage, NOR_STAGE_HEADER);
    CHECK_EQ(f.diag.fifo0 >> 8 & 0xFF, 1);
    CHECK(!nor_fifo_clean(f.diag.fifo0));
    CHECK(!f.wedged); /* nothing was sent, a later transfer on a clean FIFO is fine */
    qn = 0;
    CHECK_EQ(nor_read(&f, 0, buf, sizeof buf), 0);

    stale_rx = 1; /* a word in the RX FIFO that nobody asked for */
    nops = 0;
    CHECK_EQ(nor_read(&f, 0, buf, sizeof buf), NOR_E_FIFO);
    CHECK_EQ(nops, 0);
    CHECK_EQ(f.diag.fifo0 >> 24 & 0xFF, 1);
    stale_rx = 0;

    /* the write module sends nothing at all, not even a write enable */
    ready(&f);
    qn = 1;
    CHECK_EQ(nor_write_span(&f, BANK8, img, BANKSZ, SEAL, &st), NOR_E_FIFO);
    CHECK_EQ(st.outcome, NOR_O_WEDGED);
    CHECK_EQ(nops, 0);
    CHECK_EQ(n_erase + n_prog, 0);
    CHECK_EQ(qn, 1);

    CHECK(nor_fifo_clean(0));
    CHECK(nor_fifo_clean(0x00FF00FFu)); /* the other bits are not FIFO fills */
    CHECK(!nor_fifo_clean(0x00000100u));
    CHECK(!nor_fifo_clean(0x01000000u));
}

/* The fake itself: a busy chip ignores everything but RDSR, as the real part does. */
TEST(the_fake_chip_ignores_commands_while_it_is_busy)
{
    struct nor_flash f;
    struct nor_wstat st;
    u8 sr;

    ready(&f);
    CHECK_EQ(nor_write_span(&f, RSIZE - BANKSZ, img, 0x1000, SEAL, &st), 0);
    busy = 5;
    nops = 0;
    CHECK_EQ(nor_xfer(&f, nor_write_op_allowed, (const uint8_t[]){0x06}, 1, NULL, 0, NULL, 0, 0, 1), 0);
    CHECK_EQ(wel, 0); /* WREN while busy did nothing */
    CHECK_EQ(busy_ignored, 1);
    CHECK_EQ(nor_xfer(&f, nor_write_op_allowed, (const uint8_t[]){0x05}, 1, NULL, 0, &sr, 1, 0, 1), 0);
    CHECK_EQ(sr & 1, 1);
    CHECK_EQ(busy_ignored, 1); /* RDSR is answered */
}

/* Power cuts: at whole-program granularity and inside a program. The bank looks like a bank only if the magic is
 * all there, and the magic is the last program, after the verify of everything else. */
TEST(a_power_cut_never_leaves_a_bank_that_looks_valid_but_is_not_complete)
{
    struct nor_flash f;
    struct nor_wstat st;

    for (uint32_t cut = 1; cut <= 7; cut++) {
        ready(&f);
        prog_stop = cut;
        (void)nor_write_span(&f, BANK8, img, BANKSZ, SEAL, &st);
        CHECK_EQ(n_prog, cut);
        if (cut < 7) {
            CHECK(!magic_is_there());
            for (uint32_t i = 0; i < 4; i++)
                CHECK_EQ(flash[REGION + BANK8 + i], 0xFF);
        } else {
            CHECK_MEM(flash + REGION + BANK8, img, BANKSZ);
        }
    }
}

TEST(a_power_cut_inside_a_page_program_never_leaves_a_bank_that_looks_valid_but_is_not_complete)
{
    static const uint32_t cut_at[] = {0, 1, 2, 3, 4, 5, 100, 255, 256};
    struct nor_flash f;
    struct nor_wstat st;

    for (uint32_t prog = 1; prog <= 7; prog++) {
        for (unsigned k = 0; k < sizeof cut_at / sizeof cut_at[0]; k++) {
            ready(&f);
            torn_prog = prog;
            torn_bytes = cut_at[k];
            (void)nor_write_span(&f, BANK8, img, BANKSZ, SEAL, &st); /* a cut after the last byte is a complete write */
            CHECK_EQ(n_prog, prog);
            if (magic_is_there()) {
                /* only the magic program can show it, and then all of the rest was verified before it */
                CHECK_EQ(prog, 7);
                CHECK_MEM(flash + REGION + BANK8, img, BANKSZ);
            }
            if (prog < 7) {
                for (uint32_t i = 0; i < 4; i++)
                    CHECK_EQ(flash[REGION + BANK8 + i], 0xFF);
            }
        }
    }
}

/* A program that reports success and leaves wrong bits, and then power is lost before anything is read back: the
 * magic was never written, so the bank is not one. */
TEST(wrong_bits_and_then_a_power_cut_do_not_show_a_bank)
{
    struct nor_flash f;
    struct nor_wstat st;

    for (uint32_t bad = 1; bad <= 6; bad++) {
        ready(&f);
        prog_wrong = bad;
        prog_stop = 6; /* power lost right after the header page, before the verify */
        (void)nor_write_span(&f, BANK8, img, BANKSZ, SEAL, &st);
        CHECK(!magic_is_there());
        for (uint32_t i = 0; i < 4 && bad != 6; i++) /* program 6 is the header page: its wrong bit may hit byte 0 */
            CHECK_EQ(flash[REGION + BANK8 + i], 0xFF);
    }
}

TEST(the_owner_is_told_what_is_known_of_the_span_and_blank_only_when_it_was_read_blank)
{
    struct nor_wstat st = {0};
    const char *t[6];

    for (u32 o = NOR_O_NONE; o <= NOR_O_WEDGED; o++) {
        st.outcome = o;
        t[o] = nor_wstat_text(&st);
        CHECK(t[o] != NULL);
        CHECK(strlen(t[o]) > 0);
        CHECK_EQ(strstr(t[o], "reads blank") != NULL, o == NOR_O_BLANK);
        CHECK_EQ(strstr(t[o], "reboot") != NULL, o == NOR_O_WEDGED);
        CHECK_EQ(strstr(t[o], "unknown") != NULL, o == NOR_O_UNKNOWN || o == NOR_O_WEDGED);
    }
    for (u32 a = 0; a < 6; a++)
        for (u32 b = a + 1; b < 6; b++)
            CHECK(strcmp(t[a], t[b]));
    st.outcome = 99; /* a value nobody sets: still a warning, never "blank" */
    CHECK(strstr(nor_wstat_text(&st), "unknown"));
}

TEST(a_read_gate_does_not_pass_a_write_opcode)
{
    struct nor_flash f;
    static const uint8_t erase[4] = {0x20, 0, 0, 0};
    u8 rx[1];

    ready(&f);
    CHECK_EQ(nor_xfer(&f, nor_op_allowed, erase, 4, NULL, 0, NULL, 0, 0, 1), NOR_E_PERM);
    CHECK_EQ(nor_xfer(&f, nor_op_allowed, (const uint8_t[]){0x06}, 1, NULL, 0, NULL, 0, 0, 1), NOR_E_PERM);
    CHECK_EQ(nor_xfer(&f, nor_write_op_allowed, (const uint8_t[]){0x9F}, 1, NULL, 0, rx, 1, 0, 1), NOR_E_PERM);
    CHECK_EQ(nops, 0);
    CHECK_EQ(qn, 0);
}
