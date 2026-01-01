// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* kdvuart.c: the guest's virtual PL011 (KD_VUART) and the host side's poll. Plain memory stands in for the guarded copies. */
#include "dbg_test.h"
#include "kdvuart.h"
#include <stdlib.h>
#include <string.h>

static int mrd(void *ctx, u64 a, void *d, u32 n) { memcpy(d, (u8 *)ctx + a, n); return 0; }
static int mwr(void *ctx, u64 a, const void *s, u32 n) { memcpy((u8 *)ctx + a, s, n); return 0; }
static int mfault(void *ctx, u64 a, void *d, u32 n) { (void)ctx; (void)a; (void)d; (void)n; return -1; }

static struct kdv_page *newpage(void)
{
    struct kdv_page *p = aligned_alloc(4096, 4096 * 4);

    kdv_init(p, KDV_SUBTYPE_PL011);
    return p;
}
static struct kdv_mem mem_of(struct kdv_page *p) { return (struct kdv_mem){mrd, mwr, p}; }

/* the host polls once so the guest side calls it attached */
static void attach(struct kdv_page *p, u64 now)
{
    struct kdv_mem m = mem_of(p);
    struct kdv_poll r;
    u8 o[1];

    CHECK_EQ(kdv_host_poll(&m, 0, NULL, 0, o, 0, &r), KDV_POLL_OK);
    kdv_read(p, KDV_FR, 4, now); /* the guest notices the heartbeat */
}

TEST(kdv_reset_state)
{
    struct kdv_page *p = newpage();

    CHECK_EQ(kdv_read(p, KDV_CR, 4, 0), 0x300);
    CHECK_EQ(kdv_read(p, KDV_IFLS, 4, 0), 0x12);
    /* nobody polled: transmitter looks empty, receiver empty, modem lines asserted */
    u32 fr = kdv_read(p, KDV_FR, 4, 0);
    CHECK(fr & KDV_FR_TXFE);
    CHECK(fr & KDV_FR_RXFE);
    CHECK(!(fr & KDV_FR_TXFF));
    CHECK_EQ(fr & 7, 7);
    /* ID registers: PL011 r1p5 + PrimeCell */
    CHECK_EQ(kdv_read(p, 0xfe0, 4, 0), 0x11);
    CHECK_EQ(kdv_read(p, 0xfe4, 4, 0), 0x10);
    CHECK_EQ(kdv_read(p, 0xff0, 4, 0), 0x0d);
    CHECK_EQ(kdv_read(p, 0xffc, 4, 0), 0xb1);
    free(p);
}

TEST(kdv_detached_drops_tx)
{
    struct kdv_page *p = newpage();

    for (int i = 0; i < 100000; i++)
        kdv_write(p, KDV_DR, 4, 'x', 1000);
    CHECK_EQ(p->h.tx_head, 0);
    CHECK_EQ(p->h.tx_drop, 100000);
    CHECK(!(kdv_read(p, KDV_FR, 4, 1000) & KDV_FR_TXFF)); /* never blocks the guest */
    free(p);
}

TEST(kdv_tx_to_host_with_wrap)
{
    struct kdv_page *p = newpage();
    struct kdv_mem m = mem_of(p);
    struct kdv_poll r;
    u8 out[KDV_TX_SIZE];

    attach(p, 10);
    /* push the ring index near the wrap, then a burst that crosses it */
    for (u32 i = 0; i < KDV_TX_SIZE - 3; i++)
        kdv_write(p, KDV_DR, 4, i & 0xff, 11);
    CHECK_EQ(kdv_host_poll(&m, 0, NULL, 0, out, sizeof out, &r), KDV_POLL_OK);
    CHECK_EQ(r.got, KDV_TX_SIZE - 3);
    CHECK_EQ(r.tx_pending, 0);
    for (u32 i = 0; i < 10; i++)
        kdv_write(p, KDV_DR, 1, 0xa0 + i, 12);
    CHECK_EQ(kdv_host_poll(&m, 0, NULL, 0, out, sizeof out, &r), KDV_POLL_OK);
    CHECK_EQ(r.got, 10);
    for (u32 i = 0; i < 10; i++)
        CHECK_EQ(out[i], 0xa0 + i);
    free(p);
}

TEST(kdv_txff_backpressure_and_partial_drain)
{
    struct kdv_page *p = newpage();
    struct kdv_mem m = mem_of(p);
    struct kdv_poll r;
    u8 out[64];

    attach(p, 10);
    for (u32 i = 0; i < KDV_TX_SIZE; i++) {
        CHECK(!(kdv_read(p, KDV_FR, 4, 11) & KDV_FR_TXFF));
        kdv_write(p, KDV_DR, 4, 'a', 11);
    }
    CHECK(kdv_read(p, KDV_FR, 4, 11) & KDV_FR_TXFF);
    CHECK(!(kdv_read(p, KDV_FR, 4, 11) & KDV_FR_TXFE));
    CHECK_EQ(kdv_host_poll(&m, 0, NULL, 0, out, sizeof out, &r), KDV_POLL_OK); /* out_max bounds a poll */
    CHECK_EQ(r.got, 64);
    CHECK_EQ(r.tx_pending, KDV_TX_SIZE - 64);
    CHECK(!(kdv_read(p, KDV_FR, 4, 12) & KDV_FR_TXFF));
    CHECK_EQ(p->h.tx_drop, 0);
    free(p);
}

TEST(kdv_attach_times_out)
{
    struct kdv_page *p = newpage();

    attach(p, 100);
    CHECK(kdv_attached(p, 100 + KDV_ATTACH_MS - 1));
    CHECK(!kdv_attached(p, 100 + KDV_ATTACH_MS + 1));
    kdv_write(p, KDV_DR, 4, 'x', 100 + KDV_ATTACH_MS + 1);
    CHECK_EQ(p->h.tx_head, 0); /* dropped again */
    free(p);
}

TEST(kdv_rx_from_host)
{
    struct kdv_page *p = newpage();
    struct kdv_mem m = mem_of(p);
    struct kdv_poll r;
    u8 in[KDV_RX_SIZE + 100], out[8];

    for (u32 i = 0; i < sizeof in; i++)
        in[i] = (u8)(i * 7);
    attach(p, 1);
    CHECK_EQ(kdv_host_poll(&m, 0, in, sizeof in, out, sizeof out, &r), KDV_POLL_OK);
    CHECK_EQ(r.sent, KDV_RX_SIZE); /* the excess is not queued, the caller keeps it */
    CHECK_EQ(r.rx_free, 0);
    CHECK(kdv_read(p, KDV_FR, 4, 2) & KDV_FR_RXFF);
    CHECK(!(kdv_read(p, KDV_FR, 4, 2) & KDV_FR_RXFE));
    CHECK_EQ(kdv_read(p, KDV_RIS, 4, 2) & KDV_INT_RX, KDV_INT_RX);
    CHECK_EQ(kdv_read(p, KDV_MIS, 4, 2), 0); /* masked */
    kdv_write(p, KDV_IMSC, 4, KDV_INT_RX, 2);
    CHECK_EQ(kdv_read(p, KDV_MIS, 4, 2), KDV_INT_RX);
    for (u32 i = 0; i < KDV_RX_SIZE; i++)
        CHECK_EQ(kdv_read(p, KDV_DR, 4, 3), in[i]);
    CHECK(kdv_read(p, KDV_FR, 4, 3) & KDV_FR_RXFE);
    CHECK_EQ(kdv_read(p, KDV_DR, 4, 3), 0); /* empty: 0, counted */
    CHECK_EQ(p->h.rx_empty_reads, 1);
    /* wrap: free-running indices past the ring size */
    CHECK_EQ(kdv_host_poll(&m, 0, in, 10, out, sizeof out, &r), KDV_POLL_OK);
    CHECK_EQ(r.sent, 10);
    for (u32 i = 0; i < 10; i++)
        CHECK_EQ(kdv_read(p, KDV_DR, 1, 4), in[i]);
    free(p);
}

TEST(kdv_narrow_and_lanes)
{
    struct kdv_page *p = newpage();

    attach(p, 1);
    kdv_write(p, KDV_DR, 1, 0x41, 2); /* a byte store to DR */
    CHECK_EQ(p->tx[0], 0x41);
    kdv_write(p, KDV_DR, 4, 0xfffff142, 2); /* upper bits are error/ignored on write */
    CHECK_EQ(p->tx[1], 0x42);
    /* IBRD/FBRD/LCR_H/CR/IMSC round trip, narrow merge */
    kdv_write(p, KDV_IBRD, 4, 13, 2);
    kdv_write(p, KDV_FBRD, 4, 1, 2);
    kdv_write(p, KDV_LCRH, 4, 0x70, 2);
    kdv_write(p, KDV_CR, 4, 0x301, 2);
    CHECK_EQ(kdv_read(p, KDV_IBRD, 4, 2), 13);
    CHECK_EQ(kdv_read(p, KDV_FBRD, 4, 2), 1);
    CHECK_EQ(kdv_read(p, KDV_LCRH, 4, 2), 0x70);
    CHECK_EQ(kdv_read(p, KDV_CR, 4, 2), 0x301);
    kdv_write(p, KDV_CR + 1, 1, 0x03, 2); /* byte 1 of CR */
    CHECK_EQ(kdv_read(p, KDV_CR, 4, 2), 0x301);
    kdv_write(p, KDV_CR + 1, 1, 0x00, 2);
    CHECK_EQ(kdv_read(p, KDV_CR, 4, 2), 0x001);
    CHECK_EQ(kdv_read(p, KDV_FR + 0, 1, 2) & 0x10, 0x10); /* RXFE in the low byte lane */
    /* read-only registers ignore writes; unknown offsets count */
    u32 fr = kdv_read(p, KDV_FR, 4, 2);
    kdv_write(p, KDV_FR, 4, 0, 2);
    CHECK_EQ(kdv_read(p, KDV_FR, 4, 2), fr);
    CHECK_EQ(kdv_read(p, 0x100, 4, 2), 0);
    CHECK_EQ(p->h.unknown >= 2, 1);
    /* a 64-bit or misaligned-lane access is refused and counted */
    CHECK_EQ(kdv_read(p, KDV_FR, 8, 2), 0);
    CHECK_EQ(kdv_read(p, KDV_FR + 3, 2, 2), 0);
    CHECK_EQ(p->h.bad_size, 2);
    free(p);
}

TEST(kdv_host_poll_failures)
{
    struct kdv_page *p = newpage();
    struct kdv_mem bad = {mfault, mwr, p}, m = mem_of(p);
    struct kdv_poll r;
    u8 o[4];

    CHECK_EQ(kdv_host_poll(&bad, 0, NULL, 0, o, 4, &r), KDV_POLL_FAULT);
    p->h.magic = 0;
    CHECK_EQ(kdv_host_poll(&m, 0, NULL, 0, o, 4, &r), KDV_POLL_BAD_PAGE);
    p->h.magic = KDV_MAGIC;
    p->h.tx_head = 0xffffff00u; /* corrupt: far more than the ring holds */
    CHECK_EQ(kdv_host_poll(&m, 0, NULL, 0, o, 4, &r), KDV_POLL_OK);
    CHECK_EQ(r.got, 4);
    free(p);
}

/* a KD-like exchange: the guest sends a packet, waits for the host's ack on RX, 100 rounds, nothing lost or reordered */
TEST(kdv_roundtrip_stream)
{
    struct kdv_page *p = newpage();
    struct kdv_mem m = mem_of(p);
    struct kdv_poll r;
    u8 buf[512], ack;
    u32 seq = 0;

    attach(p, 1);
    for (int round = 0; round < 100; round++) {
        u32 n = 1 + (round * 37) % 300, got = 0;

        for (u32 i = 0; i < n; i++)
            kdv_write(p, KDV_DR, 4, (round + i) & 0xff, 5);
        ack = (u8)round;
        CHECK_EQ(kdv_host_poll(&m, 0, &ack, 1, buf, sizeof buf, &r), KDV_POLL_OK);
        got = r.got;
        CHECK_EQ(got, n);
        for (u32 i = 0; i < n; i++)
            CHECK_EQ(buf[i], (round + i) & 0xff);
        CHECK_EQ(kdv_read(p, KDV_DR, 4, 5), ack);
        seq++;
    }
    CHECK_EQ(seq, 100);
    CHECK_EQ(p->h.tx_drop, 0);
    free(p);
}
