// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Built with -DDBG_DMA_NONCOHERENT: dbg_dwc3.c cleans and invalidates what it shares with the controller. */
#include <string.h>
#include "dbg_test.h"
#include "fake_dwc3.h"
#include "fake_mem.h"
#include "dbg/dbg_dwc3.h"
#include "dbg/dbg_region.h"

#define OUT_EP 0x01
#define IN_EP  0x81

static struct dbg_dwc3 d;
static struct dbg_dwc3_cfg cfg;
static u8 dma[DBG_DMA_SIZE] __attribute__((aligned(0x4000)));
static u8 msg[8] = "12345678";
static u8 sink[64];
static u32 rx_len;

static void rx_last(void *ctx, const u8 *data, u32 len, bool short_pkt)
{
    rx_len = len;
}

TEST(noncoherent_syncs_what_the_controller_shares) {
    u8 s[8] = {0x00, 9, 1};
    u32 zlps;

    cfg = (struct dbg_dwc3_cfg){
        .regs = FAKE_DWC3_BASE,
        .iova_base = DBG_IOVA_BASE_DEFAULT,
        .dma = dma,
        .dma_size = sizeof dma,
        .tun = &dbg_cfgpage_default.tun,
    };
    fake_dwc3_reset(dma, cfg.iova_base, cfg.dma_size);
    CHECK_EQ(dwc3_init(&d, &cfg, 0), 0);
    fake_dwc3_attach(&d);
    dwc3_set_rx(&d, rx_last, NULL);
    CHECK_EQ(fake_dwc3_setup(s, sink, sizeof sink), 0); /* SET_CONFIGURATION(1) */

    /* the CPU writes: the controller reads the IN data and its TRB */
    fake_mem_civac_clear();
    CHECK_EQ(dwc3_in_submit(&d, msg, sizeof msg), 0);
    CHECK(fake_mem_civac_covers(d.in.buf, sizeof msg));
    CHECK(fake_mem_civac_covers(&d.ep[3].ring[0], sizeof(struct dwc3_trb)));
    CHECK_EQ(fake_dwc3_host_in(IN_EP, sink, sizeof sink, &zlps), sizeof msg);

    /* the controller writes: the CPU reads the OUT TRB, its buffer and the event */
    fake_mem_civac_clear();
    CHECK_EQ(fake_dwc3_host_out(OUT_EP, msg, sizeof msg), sizeof msg);
    fake_dwc3_drive(&d, 1);
    CHECK_EQ(rx_len, sizeof msg);
    CHECK(fake_mem_civac_covers(&d.ep[2].ring[0], sizeof(struct dwc3_trb)));
    CHECK(fake_mem_civac_covers(d.out_buf, sizeof msg));
    CHECK(fake_mem_civac_covers((const void *)d.evt, sizeof(u32)));
}
