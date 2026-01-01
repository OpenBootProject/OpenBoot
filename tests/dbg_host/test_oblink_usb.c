// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* OBLINK=1: the debug core's gadget as a CDC-ACM device (dbg_desc.c, dbg_dwc3.c class requests) carrying oblink_core.c frames, against the fake DWC3 host. */
#include <string.h>
#include "dbg_test.h"
#include "fake_dwc3.h"
#include "fake_mem.h"
#include "dbg/dbg_desc.h"
#include "dbg/dbg_dwc3.h"
#include "dbg/dbg_region.h"
#include "dbg/oblink_core.h"

static struct dbg_dwc3 d;
static struct dbg_dwc3_cfg cfg;
static u8 dma[DBG_DMA_SIZE] __attribute__((aligned(0x4000)));
static u8 b[256];
static struct oblink ol;
static u8 rxb[OBL_FRAME_MAX], txq[1 << 16];
static char monb[256];

static int req(u8 type, u8 request, u16 value, u16 index, u16 length)
{
    u8 s[8] = {type, request, value, value >> 8, index, index >> 8, length, length >> 8};

    return fake_dwc3_setup(s, b, sizeof b);
}

static int m_exec(void *c, const char *l, char *o, u32 m, u32 *n, u64 t) { (void)c; (void)l; (void)o; (void)m; (void)n; (void)t; return 0; }
static int m_poll(void *c, char *o, u32 m, u32 *n, u64 t) { (void)c; (void)o; (void)m; (void)n; (void)t; return 0; }

static void rx(void *ctx, const u8 *data, u32 len, bool short_pkt)
{
    (void)ctx; (void)short_pkt;
    oblink_feed(&ol, data, len, 0);
}

static void start(void)
{
    struct oblink_ops ops = {NULL, m_exec, m_poll, NULL, NULL, NULL, NULL};

    cfg = (struct dbg_dwc3_cfg){.regs = FAKE_DWC3_BASE, .iova_base = DBG_IOVA_BASE_DEFAULT, .dma = dma, .dma_size = sizeof dma, .tun = &dbg_cfgpage_default.tun};
    fake_dwc3_reset(dma, cfg.iova_base, cfg.dma_size);
    CHECK_EQ(dwc3_init(&d, &cfg, 0), 0);
    fake_dwc3_attach(&d);
    oblink_init(&ol, &ops, "t", rxb, txq, sizeof txq, monb, sizeof monb);
    dwc3_set_rx(&d, rx, NULL);
}

TEST(descriptors_are_cdc_acm_1209_316d) {
    u16 len;
    const u8 *c;

    start();
    CHECK_EQ(req(0x80, 6, 0x0100, 0, 18), 18);
    CHECK_EQ(b[4], 0x02); /* device class CDC */
    CHECK_EQ(b[8] | b[9] << 8, 0x1209);
    CHECK_EQ(b[10] | b[11] << 8, 0x316d);
    c = dbg_desc_get(2, 0, &len);
    CHECK(c != NULL);
    CHECK_EQ(len, c[2] | c[3] << 8); /* wTotalLength is the array */
    CHECK_EQ(c[4], 2);               /* two interfaces */
    CHECK_EQ(req(0x80, 6, 0x0200, 0, len), len);
    CHECK_MEM(b, c, len);
    /* walk it: every descriptor's bLength chains to the end, endpoints 0x82 (intr), 0x01 and 0x81 (bulk) */
    u32 i = 0, eps = 0;
    while (i < len) {
        CHECK(c[i] >= 2);
        if (c[i + 1] == 5)
            eps |= 1u << (c[i + 2] & 0x7f) << (c[i + 2] & 0x80 ? 8 : 0);
        i += c[i];
    }
    CHECK_EQ(i, len);
    CHECK_EQ(eps, (1u << 1) | (1u << 9) | (1u << 10));
    for (u8 s = 0; s < 4; s++) {
        const u8 *p = dbg_desc_get(3, s, &len);

        CHECK(p != NULL);
        CHECK_EQ(p[0], len);
    }
}

TEST(class_requests) {
    start();
    CHECK_EQ(req(0x00, 9, 1, 0, 0), 0);
    CHECK_EQ(req(0x21, 0x22, 3, 0, 0), 0); /* SET_CONTROL_LINE_STATE DTR|RTS */
    CHECK(d.dtr);
    CHECK_EQ(req(0x21, 0x22, 0, 0, 0), 0);
    CHECK(!d.dtr);
    CHECK_EQ(req(0xa1, 0x21, 0, 0, 7), 7);
    CHECK_EQ(b[0] | b[1] << 8, 9600 & 0xffff);
    CHECK_EQ(b[6], 8);
    {
        /* SET_LINE_CODING 115200 8N1: the OUT data stage waits for XferNotReady(data), the status is a 3-stage IN */
        u8 lc[7] = {0, 0xc2, 1, 0, 0, 0, 8}, s[8] = {0x21, 0x20, 0, 0, 0, 0, 7, 0};

        CHECK_EQ(fake_dwc3_setup(s, lc, sizeof lc), 0);
        CHECK_EQ(req(0xa1, 0x21, 0, 0, 7), 7);
        CHECK_EQ(b[1], 0xc2);
        CHECK_EQ(b[2], 1);
        CHECK_EQ(req(0x21, 0x22, 3, 0, 0), 0); /* the next SETUP is armed again */
    }
    CHECK_EQ(req(0x01, 0x0b, 0, 1, 0), 0); /* SET_INTERFACE 1 alt 0 */
    CHECK_EQ(req(0x01, 0x0b, 0, 2, 0), -1);
    CHECK_EQ(req(0x81, 0, 0, 1, 2), 2); /* GET_STATUS interface 1 */
}

/* a HELLO from the host through the bulk OUT endpoint, the reply back on bulk IN */
TEST(hello_over_the_fake_bulk_pair) {
    u8 f[64], h[12] = {1}, in[512], out[512];
    u32 n = obl_encode(f, OBL_HELLO, h, sizeof h), got, zl;
    const u8 *p;

    start();
    CHECK_EQ(req(0x00, 9, 1, 0, 0), 0);
    CHECK_EQ(fake_dwc3_host_out(0x01, f, n), n);
    fake_dwc3_drive(&d, 4);
    CHECK_EQ(ol.n_hello, 1);
    got = oblink_tx_peek(&ol, &p);
    CHECK(got > 12);
    memcpy(out, p, got);
    CHECK_EQ(dwc3_in_submit(&d, out, got), 0);
    oblink_tx_drop(&ol, got);
    fake_dwc3_drive(&d, 4);
    CHECK_EQ(fake_dwc3_host_in(0x81, in, sizeof in, &zl), got);
    CHECK_MEM(in, out, got);
    CHECK_EQ(in[5], OBL_HELLO_REPLY);
}

/* the one-TRB OUT path (DWC3_OUT_SIMPLE): each host transfer completes a TRB, the next is armed at once, a transfer that fills the TRB is taken whole */
TEST(back_to_back_out_transfers_each_get_a_trb) {
    u8 f[64], h[12] = {1}, big[0x4000 + 64];
    u32 n = obl_encode(f, OBL_HELLO, h, sizeof h);

    start();
    CHECK_EQ(req(0x00, 9, 1, 0, 0), 0);
    for (u32 i = 1; i <= 5; i++) {
        CHECK_EQ(fake_dwc3_host_out(0x01, f, n), n);
        fake_dwc3_drive(&d, 4);
        CHECK_EQ(ol.n_hello, i);
    }
    /* two HELLO frames in one transfer (one short packet at the end), then a full 16 KiB TRB of text with a HELLO behind it in the next */
    memcpy(big, f, n);
    memcpy(big + n, f, n);
    CHECK_EQ(fake_dwc3_host_out(0x01, big, 2 * n), 2 * n);
    fake_dwc3_drive(&d, 4);
    CHECK_EQ(ol.n_hello, 7);
    memset(big, 'x', 0x4000);
    CHECK_EQ(fake_dwc3_host_out(0x01, big, 0x4000), 0x4000);
    fake_dwc3_drive(&d, 4);
    CHECK_EQ(fake_dwc3_host_out(0x01, f, n), n);
    fake_dwc3_drive(&d, 4);
    CHECK_EQ(ol.n_hello, 8);
    /* more transfers than the chain has TRBs: it is started again behind the last one, and nothing is lost on the way */
    for (u32 i = 0; i < 300; i++) {
        CHECK_EQ(fake_dwc3_host_out(0x01, f, n), n);
        fake_dwc3_drive(&d, 2);
    }
    CHECK_EQ(ol.n_hello, 308);
}

/* the OUT mode is a runtime switch: chain, then simple, then chain again, in one session; the byte counters follow the bytes the engine was fed */
TEST(out_mode_switches_at_runtime) {
    u8 f[64], h[12] = {1};
    u32 n = obl_encode(f, OBL_HELLO, h, sizeof h), sent = 0;

    start();
    CHECK(dwc3_set_out_mode(&d, true));
    CHECK_EQ(req(0x00, 9, 1, 0, 0), 0);
    for (u32 round = 0; round < 3; round++) {
        for (u32 i = 0; i < 150; i++) { /* more than the chain's 128 TRBs */
            CHECK_EQ(fake_dwc3_host_out(0x01, f, n), n);
            fake_dwc3_drive(&d, 2);
            sent++;
        }
        CHECK_EQ(ol.n_hello, sent);
        CHECK_EQ(d.ep[2].n_bytes, sent * n);
        CHECK_EQ(d.ep[2].n_zero, 0);
        dwc3_set_out_mode(&d, round % 2 == 0 ? false : true); /* applies at the next arm; the running transfer finishes in its own mode */
        CHECK_EQ(dwc3_out_mode(&d), round % 2 != 0);
    }
}
