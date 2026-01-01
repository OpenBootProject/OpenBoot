// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* dbg_core.c's runtime with MON_DOCKCHANNEL: the monitor over the FIFO's registers (a register-file fake at the node's data window), next to the gadget. */
#include <stdio.h>
#include <string.h>
#include "dbg_test.h"
#include "fake_dwc3.h"
#include "fake_mem.h"
#include "dbg/dbg_core.h"
#include "dbg/dbg_dockch.h"
#include "dbg/dbg_region.h"

#define NODE 0x288E28000ULL
#define WIN  (NODE + 0x4000)

static bool use4018;
static struct {
    u8 tx[0x8000], rx[0x400];
    u32 txn, rxn, rxr, free_now;
} f;

static u32 rd(u64 off)
{
    switch (off) {
        case 0x14: return f.free_now | 0xf000; /* the bits above the mask are not the count */
        case 0x1c: return f.rxr < f.rxn ? (u32)f.rx[f.rxr++] << 8 | 0xa50000 | 0x5a : 0;
        case 0x2c: return use4018 ? 0x30000 : (f.rxn - f.rxr) | 0x30000;
        case 0x18: return use4018 ? (f.rxn - f.rxr) | 0x100 : 0x100; /* & 0x7f is the count; the bits above are not */
        default: return 0;
    }
}

static void wr(u64 off, u32 v)
{
    if (off == 4) {
        CHECK(f.free_now > 0);
        f.free_now--;
        f.tx[f.txn++] = (u8)v;
    }
}

static void start(bool with_base)
{
    volatile struct dbg_cfg *c = &dbg_mbox()->cfg;
    static bool mapped;

    if (!mapped) {
        fake_mem_mmio(WIN, 0x100, rd, wr);
        mapped = true;
    }
    use4018 = false;
    memset(&f, 0, sizeof f);
    f.free_now = 0x800;
    c->drd_base = FAKE_DWC3_BASE;
    c->iova_base = DBG_IOVA_BASE_DEFAULT;
    dbg_mbox()->dockch_base = with_base ? NODE : 0;
    dbg_mbox()->dockch_lock = 0;
    fake_dwc3_reset(dbg_dma_window(), c->iova_base, DBG_DMA_SIZE);
    dbg_runtime_init(0);
    fake_dwc3_attach(dbg_usb());
}

static void send(const char *body)
{
    u8 sum = 0;

    f.rx[f.rxn++] = '$';
    for (const char *p = body; *p; p++) {
        sum += (u8)*p;
        f.rx[f.rxn++] = (u8)*p;
    }
    f.rxn += snprintf((char *)f.rx + f.rxn, 8, "#%02x", sum);
}

static const char *txs(void)
{
    f.tx[f.txn] = 0;
    return (const char *)f.tx;
}

TEST(dockch_runtime_serves_the_monitor_on_the_fifo_with_the_gadget_up) {
    start(true);
    send("qSupported");
    for (int i = 0; i < 4; i++) {
        fake_now += 1000;
        dbg_poll_once(fake_now);
    }
    CHECK(strstr(txs(), "+$PacketSize=10000;")); /* masked count (0x30000 high bits ignored), byte in bits 15:8 */
    CHECK_EQ(dbg_mbox()->dockch_lock, DOCKCH_LOCK_FREE);
}

TEST(dockch_runtime_without_a_base_leaves_the_fifo_alone) {
    start(false);
    send("qSupported");
    for (int i = 0; i < 4; i++) {
        fake_now += 1000;
        dbg_poll_once(fake_now);
    }
    CHECK_EQ(f.txn, 0);
    CHECK_EQ(f.rxr, 0); /* nothing popped */
}

TEST(dockch_runtime_the_free_count_is_masked_to_12_bits) {
    start(true);
    f.free_now = 3;
    send("qSupported");
    for (int i = 0; i < 4; i++) {
        fake_now += 1000;
        dbg_poll_once(fake_now);
    }
    CHECK_EQ(f.txn, 3); /* and never more than the room */
}

TEST(dockch_runtime_takes_bytes_by_the_4018_status_when_the_402c_count_stays_zero) {
    start(true);
    use4018 = true;
    send("qSupported");
    for (int i = 0; i < 4; i++) {
        fake_now += 1000;
        dbg_poll_once(fake_now);
    }
    CHECK(strstr(txs(), "+$PacketSize=10000;"));
}

TEST(dockch_runtime_publishes_its_counters_for_the_main_cores_line) {
    start(true);
    send("qSupported");
    for (int i = 0; i < 4; i++) {
        fake_now += 1000;
        dbg_poll_once(fake_now);
    }
    CHECK(dbg_mbox()->dockch_passes >= 4);
    CHECK_EQ(dbg_mbox()->dockch_rx, f.rxr);
    CHECK_EQ(dbg_mbox()->dockch_tx, f.txn);
    CHECK_EQ(dbg_mbox()->dockch_busy, 0);
    CHECK_EQ(dbg_mbox()->dockch_last & 0xff, f.rx[f.rxn - 1]);                  /* the newest RX byte is in the low byte */
    CHECK_EQ((dbg_mbox()->dockch_last >> 8) & 0xff, f.rx[f.rxn - 2]);
}
