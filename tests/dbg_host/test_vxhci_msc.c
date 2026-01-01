// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* The virtual xHCI's second slot and port: vMSC (Bulk-Only mass storage) on port 2, driven by a host "guest driver" over fake RAM.
 * The keyboard on port 1 must not notice it. */
#include <string.h>
#include "dbg_test.h"
#include "fake_xhci_drv.h"
#include "vkbd.h"
#include "vmsc.h"
#include "vusb_dev.h"
#include "vxhci.h"

/* where this test puts slot 2's things inside the driver's RAM, clear of fake_xhci_drv's own */
#define S2_EP0   0x40000u
#define S2_IN    0x41000u /* bulk IN ring, DCI 3 */
#define S2_OUT   0x42000u /* bulk OUT ring, DCI 4 */
#define S2_OCTX  0x43000u /* slot 2 output context */
#define S2_CBW   0x44000u
#define S2_CSW   0x44100u
#define S2_CTL   0x45000u /* EP0 data */
#define S2_BUF   0x48000u /* data-in buffers, 4 KiB apart */

static struct vxhci x;
static struct vinput_page pg;
static struct fdrv d;
static struct vusb_dev dev;
static struct vkbd kbd;
static struct vmsc msc;
static const struct vusb_iface kbd_row = {1, 1, 1, 10, 8, vusb_kbd_report_desc, 65, &vkbd_ops, &kbd};
static u8 lun0[64 * 1024], lun1[8 * 1024];
static struct vxhci_trb ev[32];

struct ring {
    u32 off, idx;
    u8 cyc;
};
static struct ring r_ep0, r_in, r_out;
static u32 er_n; /* the event ring's size for the next drv(); 0 = 256 */

static u64 ipa(u32 off) { return d.ipa + off; }
static u32 reg(u32 off) { return (u32)vxhci_read(&x, off, 4, d.now_us); }
static void regw(u32 off, u32 v) { vxhci_write(&x, off, 4, v, d.now_us += 1000); }

static void rput(struct ring *r, u32 type, u64 param, u32 status, u32 flags)
{
    u32 *t = (u32 *)fdrv_ptr(&d, ipa(r->off + r->idx++ * 16));

    t[0] = (u32)param;
    t[1] = (u32)(param >> 32);
    t[2] = status;
    __atomic_store_n(&t[3], flags | type << 10 | r->cyc, __ATOMIC_RELEASE);
}

static void drv(bool media)
{
    memset(&pg, 0, sizeof pg);
    vkbd_init(&kbd, &pg);
    CHECK(vusb_init(&dev, &kbd_row, 1, VUSB_PID_B2, &pg));
    fdrv_init(&d, &x, &dev, &pg, er_n ? er_n : 256);
    if (media) {
        struct vmsc_lun l[2] = {{lun0, sizeof lun0, 512, "Install media"}, {lun1, sizeof lun1, 512, "Drivers"}};

        for (u32 i = 0; i < sizeof lun0; i++)
            lun0[i] = (u8)(i * 7 + (i >> 8));
        memset(lun1, 0x5A, sizeof lun1);
        vmsc_init(&msc, l, 2);
        vxhci_attach_msc(&x, &msc);
    }
    memset(&r_ep0, 0, sizeof r_ep0);
    r_ep0.off = S2_EP0, r_ep0.cyc = 1;
    r_in = r_out = r_ep0;
    r_in.off = S2_IN;
    r_out.off = S2_OUT;
}

/* the first Transfer Event's completion code in the events the model queued; 0 = none. d.nev/ev keep them all. */
static u32 nev;
static u32 take(void)
{
    u32 cc = 0;

    nev = 0;
    for (u32 i = 0, n = fdrv_events(&d, ev, 32); i < n; i++) {
        if (VX_TRB_TYPE(ev[i].ctrl) != VX_TRB_EV_TRANSFER)
            continue;
        if (!nev++)
            cc = ev[i].status >> 24;
    }
    return cc;
}

static u32 s2_ctrl(u8 bm, u8 req, u16 val, u16 idx, u16 len)
{
    u64 setup = bm | (u64)req << 8 | (u64)val << 16 | (u64)idx << 32 | (u64)len << 48;
    bool in = bm & 0x80;

    rput(&r_ep0, VX_TRB_SETUP, setup, 8, VX_TRB_IDT | (len ? (in ? 3u : 2u) : 0u) << 16);
    if (len)
        rput(&r_ep0, VX_TRB_DATA, ipa(S2_CTL), len, in ? VX_TRB_DIR_IN | VX_TRB_ISP : 0);
    rput(&r_ep0, VX_TRB_STATUS, 0, 0, VX_TRB_IOC | (len && in ? 0 : VX_TRB_DIR_IN));
    regw(0x3008, 1); /* doorbell of slot 2, EP0 */
    return take();
}

static u8 *ctl(void) { return fdrv_ptr(&d, ipa(S2_CTL)); }

/* keyboard enumerated as slot 1, then port 2 reset, Enable Slot, Address Device and the descriptor reads: slot 2 is addressed */
static void msc_addressed(void)
{
    u32 slot = 0, *in = (u32 *)fdrv_ptr(&d, d.in_ctx);

    CHECK(fdrv_enumerate(&d));
    regw(0x430, VX_PORTSC_PR);
    CHECK_EQ(fdrv_cmd(&d, VX_TRB_ENABLE_SLOT, 0, 0, &slot), VX_CC_SUCCESS);
    CHECK_EQ(slot, 2);
    ((u64 *)fdrv_ptr(&d, d.dcbaa))[2] = ipa(S2_OCTX);
    memset(in, 0, 33 * 32);
    in[1] = 3;
    in[8] = 1u << 27 | 3u << 20; /* one context entry, speed 3 (high) */
    in[9] = 2u << 16;            /* root port 2 */
    in[16 + 1] = VX_EP_TYPE_CONTROL << 3 | 64u << 16;
    in[16 + 2] = (u32)ipa(S2_EP0) | 1;
    in[16 + 3] = (u32)(ipa(S2_EP0) >> 32);
    CHECK_EQ(fdrv_cmd(&d, VX_TRB_ADDRESS_DEV, d.in_ctx, 2u << 24, NULL), VX_CC_SUCCESS);
}

static void configure_bulk(void)
{
    u32 *in = (u32 *)fdrv_ptr(&d, d.in_ctx);

    memset(in, 0, 33 * 32);
    in[1] = 1 | 1u << 3 | 1u << 4;
    in[8] = 4u << 27 | 3u << 20;
    in[8 + 8 * 3 + 1] = VX_EP_TYPE_BULK_IN << 3 | 512u << 16;
    in[8 + 8 * 3 + 2] = (u32)ipa(S2_IN) | 1;
    in[8 + 8 * 3 + 3] = (u32)(ipa(S2_IN) >> 32);
    in[8 + 8 * 4 + 1] = VX_EP_TYPE_BULK_OUT << 3 | 512u << 16;
    in[8 + 8 * 4 + 2] = (u32)ipa(S2_OUT) | 1;
    in[8 + 8 * 4 + 3] = (u32)(ipa(S2_OUT) >> 32);
    CHECK_EQ(fdrv_cmd(&d, VX_TRB_CONFIGURE_EP, d.in_ctx, 2u << 24, NULL), VX_CC_SUCCESS);
}

static void msc_configured(void)
{
    msc_addressed();
    CHECK_EQ(s2_ctrl(0x00, 9, 1, 0, 0), VX_CC_SUCCESS);
    configure_bulk();
    take();
}

/* a CBW on the bulk OUT ring, the doorbell; the completion code of its event */
static u32 cbw(const u8 *cdb, u32 cdb_len, u32 dtl, bool in, u32 sig_flip)
{
    u8 *b = fdrv_ptr(&d, ipa(S2_CBW));

    memset(b, 0, 31);
    memcpy(b, "USBC", 4);
    b[0] ^= sig_flip;
    b[4] = 0x11, b[5] = 0x22;
    b[8] = (u8)dtl, b[9] = (u8)(dtl >> 8), b[10] = (u8)(dtl >> 16);
    b[12] = in ? 0x80 : 0;
    b[14] = (u8)cdb_len;
    memcpy(b + 15, cdb, cdb_len);
    rput(&r_out, VX_TRB_NORMAL, ipa(S2_CBW), 31, VX_TRB_IOC);
    regw(0x3008, 4);
    return take();
}

static u32 read10(u32 lba, u32 n, u32 sig_flip)
{
    u8 cdb[10] = {0x28, 0, (u8)(lba >> 24), (u8)(lba >> 16), (u8)(lba >> 8), (u8)lba, 0, (u8)(n >> 8), (u8)n, 0};

    return cbw(cdb, 10, n * 512, true, sig_flip);
}

static u32 csw(u32 trb_len)
{
    rput(&r_in, VX_TRB_NORMAL, ipa(S2_CSW), trb_len, VX_TRB_IOC | VX_TRB_ISP);
    regw(0x3008, 3);
    return take();
}

TEST(vx_msc_enumerate_port2) {
    u32 p2;

    drv(true);
    CHECK_EQ(reg(0x04), 0x02000102);
    CHECK_EQ(reg(0x8018), 0x201); /* USB 2.0 ports 1..2 */
    CHECK_EQ(reg(0x430), VX_PORTSC_ATTACHED_HS);
    msc_addressed();
    p2 = reg(0x430);
    CHECK(p2 & VX_PORTSC_CCS);
    CHECK(p2 & VX_PORTSC_PED);
    CHECK_EQ(p2 >> 10 & 0xF, 3);
    CHECK_EQ(x.slot[1].state, VX_SLOT_ADDRESSED);
    CHECK_EQ(x.slot[0].state, VX_SLOT_CONFIGURED); /* the keyboard is untouched */
    CHECK_EQ(s2_ctrl(0x80, 6, 0x0100, 0, 18), VX_CC_SUCCESS);
    CHECK_EQ(ctl()[0], 18);
    CHECK_EQ(ctl()[8] | ctl()[9] << 8, VMSC_VID);
    CHECK_EQ(s2_ctrl(0x80, 6, 0x0200, 0, 32), VX_CC_SUCCESS);
    CHECK_EQ(ctl()[2], 32); /* wTotalLength */
    CHECK_EQ(s2_ctrl(0x80, 6, 0x0303, 0x0409, 255), VX_CC_SHORT_PACKET); /* string 3, shorter than asked */
    CHECK_EQ(ctl()[1], 3);
    CHECK_EQ(s2_ctrl(0x80, 6, 0x0700, 0, 10), VX_CC_STALL); /* no other-speed configuration descriptor */
    CHECK_EQ(fdrv_cmd(&d, VX_TRB_RESET_EP, 0, 2u << 24 | 1u << 16, NULL), VX_CC_SUCCESS);
    CHECK_EQ(fdrv_cmd(&d, VX_TRB_SET_TR_DEQ, ipa(S2_EP0) + r_ep0.idx * 16 | 1, 2u << 24 | 1u << 16, NULL), VX_CC_SUCCESS);
    CHECK_EQ(s2_ctrl(0x00, 9, 1, 0, 0), VX_CC_SUCCESS);
    configure_bulk();
    CHECK_EQ(x.slot[1].state, VX_SLOT_CONFIGURED);
    CHECK_EQ(x.slot[1].ep[3].state, VX_EP_RUNNING);
    CHECK_EQ(x.slot[1].ep[3].type, VX_EP_TYPE_BULK_IN);
    CHECK_EQ(x.slot[1].ep[4].state, VX_EP_RUNNING);
    CHECK_EQ(x.slot[1].ep[4].type, VX_EP_TYPE_BULK_OUT);
    CHECK_EQ(x.slot[1].ep[4].mps, 512);
    CHECK_EQ(pg.c.cmd_errors, 0);
    CHECK_EQ(d.bad_n, 0);
    CHECK(!(x.usbsts & VX_STS_HCE));
}

TEST(vx_msc_bot_read10_through_trbs) {
    const u8 *csw_b = fdrv_ptr(&d, ipa(S2_CSW));
    u32 residue;

    drv(true);
    msc_configured();
    CHECK_EQ(read10(2, 24, 0), VX_CC_SUCCESS); /* the CBW on OUT */
    CHECK_EQ(nev, 1);
    CHECK_EQ(ev[0].ctrl >> 16 & 0x1F, 4);
    CHECK_EQ(ev[0].ctrl >> 24, 2);
    CHECK_EQ(ev[0].param, ipa(S2_OUT));
    rput(&r_in, VX_TRB_NORMAL, ipa(S2_BUF), 4096, VX_TRB_CH);
    rput(&r_in, VX_TRB_NORMAL, ipa(S2_BUF + 4096), 4096, VX_TRB_CH);
    rput(&r_in, VX_TRB_NORMAL, ipa(S2_BUF + 8192), 4096, VX_TRB_IOC | VX_TRB_ISP);
    regw(0x3008, 3); /* one doorbell: the whole TD */
    CHECK_EQ(take(), VX_CC_SUCCESS);
    CHECK_EQ(nev, 1);
    CHECK_EQ(ev[0].ctrl >> 16 & 0x1F, 3);
    CHECK_EQ(ev[0].param, ipa(S2_IN) + 32); /* the last TRB of the TD */
    CHECK_EQ(ev[0].status & 0xFFFFFF, 0);
    CHECK_MEM(fdrv_ptr(&d, ipa(S2_BUF)), lun0 + 2 * 512, 12288);
    CHECK_EQ(csw(64), VX_CC_SHORT_PACKET); /* ISP: the 13-byte CSW is short of the 64 asked */
    CHECK_EQ(nev, 1);
    residue = ev[0].status & 0xFFFFFF;
    CHECK_EQ(residue, 64 - 13);
    CHECK_EQ(ev[0].param, ipa(S2_IN) + 48);
    CHECK_MEM(csw_b, "USBS", 4);
    CHECK_EQ(csw_b[4], 0x11);
    CHECK_EQ(csw_b[12], 0);
    CHECK_EQ(msc.rd[0], 24);
    CHECK_EQ(x.slot[1].ep[3].deq, ipa(S2_IN) + 64);
    CHECK(!(x.usbsts & VX_STS_HCE));
}

TEST(vx_msc_bad_buffer_sets_hce) {
    drv(true);
    msc_configured();
    CHECK_EQ(read10(0, 8, 0), VX_CC_SUCCESS);
    rput(&r_in, VX_TRB_NORMAL, 0x1000, 4096, VX_TRB_IOC); /* not in the guest's RAM */
    regw(0x3008, 3);
    CHECK(x.usbsts & VX_STS_HCE);
    CHECK_EQ(pg.c.bad_dma, 1);
    CHECK_EQ(take(), 0);
    /* a CBW buffer outside the RAM as well */
    drv(true);
    msc_configured();
    rput(&r_out, VX_TRB_NORMAL, 0x1000, 31, VX_TRB_IOC);
    regw(0x3008, 4);
    CHECK(x.usbsts & VX_STS_HCE);
    CHECK_EQ(pg.c.bad_dma, 1);
}

TEST(vx_msc_reset_recovery) {
    const u8 tur[6] = {0};
    const u8 *csw_b = fdrv_ptr(&d, ipa(S2_CSW));

    drv(true);
    msc_configured();
    CHECK_EQ(cbw(tur, 6, 0, false, 0x01), VX_CC_STALL); /* a CBW with a bad signature */
    CHECK_EQ(ev[0].ctrl >> 16 & 0x1F, 4);
    CHECK_EQ(x.slot[1].ep[4].state, VX_EP_HALTED);
    regw(0x3008, 4); /* a doorbell on a halted endpoint does nothing */
    CHECK_EQ(take(), 0);
    CHECK_EQ(s2_ctrl(0x21, 0xFF, 0, 0, 0), VX_CC_SUCCESS); /* BOT reset */
    CHECK_EQ(fdrv_cmd(&d, VX_TRB_RESET_EP, 0, 2u << 24 | 4u << 16, NULL), VX_CC_SUCCESS);
    CHECK_EQ(x.slot[1].ep[4].state, VX_EP_STOPPED);
    CHECK_EQ(fdrv_cmd(&d, VX_TRB_SET_TR_DEQ, ipa(S2_OUT) + r_out.idx * 16 | 1, 2u << 24 | 4u << 16, NULL), VX_CC_SUCCESS);
    CHECK_EQ(s2_ctrl(0x02, 1, 0, 0x02, 0), VX_CC_SUCCESS); /* CLEAR_FEATURE(HALT) on bulk OUT */
    CHECK_EQ(s2_ctrl(0x02, 1, 0, 0x81, 0), VX_CC_SUCCESS); /* and on bulk IN */
    CHECK_EQ(cbw(tur, 6, 0, false, 0), VX_CC_SUCCESS);    /* the doorbell restarts the stopped endpoint */
    CHECK_EQ(x.slot[1].ep[4].state, VX_EP_RUNNING);
    CHECK_EQ(csw(13), VX_CC_SUCCESS);
    CHECK_MEM(csw_b, "USBS", 4);
    CHECK_EQ(csw_b[12], 0);
    CHECK_EQ(msc.bad_cbw, 1);
}

TEST(vx_msc_port2_absent_without_media) {
    u32 slot = 0;

    drv(false);
    CHECK_EQ(reg(0x04), 0x02000102); /* the capabilities do not depend on the media */
    CHECK_EQ(reg(0x430), VX_PORTSC_EMPTY);
    CHECK(fdrv_start(&d));
    CHECK_EQ(fdrv_events(&d, ev, 32), 1); /* the keyboard's port event only */
    CHECK_EQ(ev[0].param >> 24, 1);
    regw(0x430, VX_PORTSC_PR);
    CHECK_EQ(reg(0x430), VX_PORTSC_EMPTY); /* nothing to reset */
    CHECK_EQ(fdrv_cmd(&d, VX_TRB_ENABLE_SLOT, 0, 0, &slot), VX_CC_SUCCESS);
    ((u64 *)fdrv_ptr(&d, d.dcbaa))[1] = d.out_ctx;
    memset(fdrv_ptr(&d, d.in_ctx), 0, 33 * 32);
    ((u32 *)fdrv_ptr(&d, d.in_ctx))[1] = 3;
    ((u32 *)fdrv_ptr(&d, d.in_ctx))[8 + 1] = 2u << 16; /* root port 2 */
    ((u32 *)fdrv_ptr(&d, d.in_ctx))[16 + 1] = VX_EP_TYPE_CONTROL << 3 | 64u << 16;
    CHECK_EQ(fdrv_cmd(&d, VX_TRB_ADDRESS_DEV, d.in_ctx, (u32)slot << 24, NULL), VX_CC_TRB_ERROR);
}

TEST(vx_kbd_unchanged) {
    static const struct vkbd_event down = {0x04, 1}, up = {0x04, 0};
    static const u8 want[2][8] = {{0, 0, 4, 0, 0, 0, 0, 0}, {0}};
    u8 rep[4][8];

    drv(true);
    CHECK(fdrv_enumerate(&d)); /* port 1 and the keyboard's slot 1 with the second port present and unreset */
    CHECK_EQ(x.slot[0].state, VX_SLOT_CONFIGURED);
    CHECK_EQ(pg.c.cmd_errors, 0);
    CHECK_EQ(pg.c.xfer_errors, 0);
    vkbd_apply(&kbd, &down, 1);
    vkbd_apply(&kbd, &up, 1);
    vxhci_pump(&x, d.now_us += 10000);
    CHECK_EQ(fdrv_take_in(&d, rep, 4), 2);
    CHECK_MEM(rep[0], want[0], 8);
    CHECK_MEM(rep[1], want[1], 8);
    CHECK_EQ(pg.c.reports_done, 2);
}

/* ---- the guest-value bounds of the bulk path ---- */

/* Configure Endpoint of one endpoint, DCI `dci` of the given type, for slot `slot` */
static u32 cfg_one(u32 slot, u32 dci, u32 type)
{
    u32 *in = (u32 *)fdrv_ptr(&d, d.in_ctx);

    memset(in, 0, 33 * 32);
    in[1] = 1 | 1u << dci;
    in[8] = dci << 27 | 3u << 20;
    in[8 + 8 * dci + 1] = type << 3 | 512u << 16;
    in[8 + 8 * dci + 2] = (u32)ipa(S2_IN) | 1;
    in[8 + 8 * dci + 3] = (u32)(ipa(S2_IN) >> 32);
    return fdrv_cmd(&d, VX_TRB_CONFIGURE_EP, d.in_ctx, slot << 24, NULL);
}

TEST(vx_msc_buffer_straddling_ram_end_sets_hce) {
    /* an IN buffer that starts inside the RAM and runs 100 bytes past its end */
    drv(true);
    msc_configured();
    CHECK_EQ(read10(0, 8, 0), VX_CC_SUCCESS);
    rput(&r_in, VX_TRB_NORMAL, ipa(FDRV_LEN - 100), 4096, VX_TRB_IOC);
    regw(0x3008, 3);
    CHECK(x.usbsts & VX_STS_HCE);
    CHECK_EQ(pg.c.bad_dma, 1);
    CHECK_EQ(d.bad_n, 1); /* the one refused access */
    CHECK_EQ(fdrv_ptr(&d, ipa(FDRV_LEN - 100))[0], 0); /* nothing of the buffer's first part written either */
    CHECK_EQ(take(), 0);
    /* an OUT buffer (the CBW) the same way */
    drv(true);
    msc_configured();
    rput(&r_out, VX_TRB_NORMAL, ipa(FDRV_LEN - 20), 31, VX_TRB_IOC);
    regw(0x3008, 4);
    CHECK(x.usbsts & VX_STS_HCE);
    CHECK_EQ(pg.c.bad_dma, 1);
    CHECK_EQ(d.bad_n, 1);
}

TEST(vx_msc_buffer_address_wrap_sets_hce) {
    /* base + length wraps past 2^64 */
    drv(true);
    msc_configured();
    CHECK_EQ(read10(0, 8, 0), VX_CC_SUCCESS);
    rput(&r_in, VX_TRB_NORMAL, 0xFFFFFFFFFFFFFFF8ULL, 4096, VX_TRB_IOC);
    regw(0x3008, 3);
    CHECK(x.usbsts & VX_STS_HCE);
    CHECK_EQ(pg.c.bad_dma, 1);
    CHECK_EQ(d.bad_n, 1);
    CHECK_EQ(take(), 0);
}

TEST(vx_msc_bulk_td_of_65_trbs_is_refused) {
    const u8 tur[6] = {0};

    /* 64 TRBs, the last without CH: the longest TD the model takes */
    drv(true);
    msc_configured();
    CHECK_EQ(read10(0, 8, 0), VX_CC_SUCCESS);
    for (u32 i = 0; i < 64; i++)
        rput(&r_in, VX_TRB_NORMAL, ipa(S2_BUF + i * 64), 64, i == 63 ? VX_TRB_IOC : VX_TRB_CH);
    regw(0x3008, 3);
    CHECK_EQ(take(), VX_CC_SUCCESS);
    CHECK_MEM(fdrv_ptr(&d, ipa(S2_BUF)), lun0, 4096);
    /* 65: the 64th still chains */
    drv(true);
    msc_configured();
    CHECK_EQ(cbw(tur, 6, 0, false, 0), VX_CC_SUCCESS);
    for (u32 i = 0; i < 65; i++)
        rput(&r_in, VX_TRB_NORMAL, ipa(S2_BUF + i * 64), 64, i == 64 ? VX_TRB_IOC : VX_TRB_CH);
    regw(0x3008, 3);
    CHECK_EQ(take(), VX_CC_TRB_ERROR);
    CHECK_EQ(nev, 1);
    CHECK_EQ(ev[0].param, ipa(S2_IN) + 63 * 16); /* the 64th TRB */
    CHECK_EQ(x.slot[1].ep[3].state, VX_EP_HALTED);
    CHECK_EQ(x.slot[1].ep[3].deq, ipa(S2_IN) + 64 * 16);
    CHECK_EQ(msc.state, 4); /* nothing was moved: the CSW is still waiting */
    CHECK(!(x.usbsts & VX_STS_HCE));
}

TEST(vx_msc_bulk_idt_and_setup_trbs_are_refused) {
    drv(true);
    msc_configured();
    rput(&r_out, VX_TRB_NORMAL, ipa(S2_CBW), 8, VX_TRB_IDT | VX_TRB_IOC); /* immediate data on a bulk ring */
    regw(0x3008, 4);
    CHECK_EQ(take(), VX_CC_TRB_ERROR);
    CHECK_EQ(ev[0].param, ipa(S2_OUT));
    CHECK_EQ(x.slot[1].ep[4].state, VX_EP_HALTED);
    CHECK_EQ(msc.state, 0);
    drv(true);
    msc_configured();
    rput(&r_in, VX_TRB_SETUP, 0, 8, VX_TRB_IDT | VX_TRB_IOC); /* a control TRB on a bulk ring */
    regw(0x3008, 3);
    CHECK_EQ(take(), VX_CC_TRB_ERROR);
    CHECK_EQ(ev[0].param, ipa(S2_IN));
    CHECK_EQ(x.slot[1].ep[3].state, VX_EP_HALTED);
    CHECK(!(x.usbsts & VX_STS_HCE));
}

TEST(vx_msc_configure_checks_endpoint_type_and_dci) {
    drv(true);
    msc_addressed();
    CHECK_EQ(cfg_one(2, 3, VX_EP_TYPE_BULK_OUT), VX_CC_PARAMETER); /* IN endpoint declared OUT */
    CHECK_EQ(cfg_one(2, 4, VX_EP_TYPE_BULK_IN), VX_CC_PARAMETER);
    CHECK_EQ(cfg_one(2, 3, VX_EP_TYPE_INT_IN), VX_CC_PARAMETER); /* the keyboard's type on vMSC */
    CHECK_EQ(cfg_one(2, 2, VX_EP_TYPE_BULK_OUT), VX_CC_PARAMETER); /* vMSC has DCI 3 and 4 only */
    CHECK_EQ(cfg_one(2, 5, VX_EP_TYPE_BULK_IN), VX_CC_PARAMETER);
    CHECK_EQ(x.slot[1].state, VX_SLOT_ADDRESSED);
    CHECK_EQ(x.slot[1].ep[3].state, VX_EP_DISABLED);
    CHECK_EQ(x.slot[1].ep[4].state, VX_EP_DISABLED);
    CHECK_EQ(cfg_one(2, 3, VX_EP_TYPE_BULK_IN), VX_CC_SUCCESS); /* the right one still goes */
    /* a bulk type on the keyboard's slot */
    drv(true);
    CHECK(fdrv_enumerate(&d));
    CHECK_EQ(cfg_one(1, 3, VX_EP_TYPE_BULK_IN), VX_CC_PARAMETER);
    CHECK_EQ(cfg_one(1, 4, VX_EP_TYPE_BULK_OUT), VX_CC_PARAMETER);
    CHECK(!(x.usbsts & VX_STS_HCE));
}

TEST(vx_msc_second_slot_on_the_same_port_is_refused) {
    u32 slot = 0, *in = (u32 *)fdrv_ptr(&d, d.in_ctx);

    drv(true);
    CHECK(fdrv_enumerate(&d)); /* slot 1 is on port 1 */
    regw(0x430, VX_PORTSC_PR);
    CHECK_EQ(fdrv_cmd(&d, VX_TRB_ENABLE_SLOT, 0, 0, &slot), VX_CC_SUCCESS);
    CHECK_EQ(slot, 2);
    ((u64 *)fdrv_ptr(&d, d.dcbaa))[2] = ipa(S2_OCTX);
    memset(in, 0, 33 * 32);
    in[1] = 3;
    in[8] = 1u << 27 | 3u << 20;
    in[9] = 1u << 16; /* root port 1, which slot 1 has */
    in[16 + 1] = VX_EP_TYPE_CONTROL << 3 | 64u << 16;
    in[16 + 2] = (u32)ipa(S2_EP0) | 1;
    in[16 + 3] = (u32)(ipa(S2_EP0) >> 32);
    CHECK_EQ(fdrv_cmd(&d, VX_TRB_ADDRESS_DEV, d.in_ctx, 2u << 24, NULL), VX_CC_TRB_ERROR);
    CHECK_EQ(x.slot[1].state, VX_SLOT_ENABLED);
    CHECK_EQ(x.slot[0].state, VX_SLOT_CONFIGURED);
}

TEST(vx_msc_event_ring_full_defers_the_td_until_erdp) {
    /* 32 TRBs: 31 events fit. Thirty command completions left unread leave room for one; a TD of two IOC TRBs needs three. */
    er_n = 32;
    drv(true);
    er_n = 0;
    msc_configured();
    CHECK_EQ(read10(0, 16, 0), VX_CC_SUCCESS);
    for (u32 i = 0; i < 30; i++) {
        fdrv_post(&d, VX_TRB_NOOP_CMD, 0, 0);
        fdrv_db0(&d);
    }
    memset(fdrv_ptr(&d, ipa(S2_BUF)), 0xEE, 8192);
    rput(&r_in, VX_TRB_NORMAL, ipa(S2_BUF), 4096, VX_TRB_CH | VX_TRB_IOC);
    rput(&r_in, VX_TRB_NORMAL, ipa(S2_BUF + 4096), 4096, VX_TRB_IOC);
    regw(0x3008, 3);
    CHECK_EQ(fdrv_ptr(&d, ipa(S2_BUF))[0], 0xEE); /* not run */
    CHECK_EQ(x.slot[1].ep[3].deq, ipa(S2_IN));
    CHECK(x.pg->c.ev_full > 0);
    CHECK_EQ(fdrv_events(&d, ev, 32), 30); /* the completions; the ERDP write retries the TD */
    CHECK_EQ(take(), VX_CC_SUCCESS);
    CHECK_EQ(nev, 2);
    CHECK_MEM(fdrv_ptr(&d, ipa(S2_BUF)), lun0, 8192);
    CHECK_EQ(x.slot[1].ep[3].deq, ipa(S2_IN) + 32);
    CHECK(!(x.usbsts & VX_STS_HCE));
}

TEST(vx_msc_short_in_mid_td_skips_the_rest) {
    const u8 tur[6] = {0};

    drv(true);
    msc_configured();
    CHECK_EQ(cbw(tur, 6, 0, false, 0), VX_CC_SUCCESS);
    /* the 13-byte CSW lands in the first TRB; the second has IOC but is skipped, without an event */
    rput(&r_in, VX_TRB_NORMAL, ipa(S2_CSW), 64, VX_TRB_CH | VX_TRB_ISP);
    rput(&r_in, VX_TRB_NORMAL, ipa(S2_CSW + 64), 64, VX_TRB_IOC | VX_TRB_ISP);
    regw(0x3008, 3);
    CHECK_EQ(take(), VX_CC_SHORT_PACKET);
    CHECK_EQ(nev, 1);
    CHECK_EQ(ev[0].param, ipa(S2_IN));
    CHECK_EQ(ev[0].status & 0xFFFFFF, 64 - 13);
    CHECK_MEM(fdrv_ptr(&d, ipa(S2_CSW)), "USBS", 4);
    CHECK_EQ(x.slot[1].ep[3].deq, ipa(S2_IN) + 32); /* the whole TD is behind the dequeue */
    CHECK_EQ(x.slot[1].ep[3].state, VX_EP_RUNNING);
    CHECK_EQ(msc.state, 0);
    CHECK(!(x.usbsts & VX_STS_HCE));
}

/* an IN TD queued before any CBW: vMSC has nothing to send, the TD waits (seen) */
static void nak_td(void)
{
    const u8 tur[6] = {0};

    drv(true);
    msc_configured();
    CHECK_EQ(csw(13), 0); /* NAK: no event, the dequeue stays */
    CHECK(x.slot[1].ep[3].seen);
    CHECK_EQ(x.slot[1].ep[3].deq, ipa(S2_IN));
    CHECK_EQ(cbw(tur, 6, 0, false, 0), VX_CC_SUCCESS);
}

TEST(vx_msc_nak_then_pump_completes_the_td) {
    nak_td();
    CHECK_EQ(take(), 0);
    vxhci_pump(&x, d.now_us += 10000);
    CHECK_EQ(take(), VX_CC_SUCCESS);
    CHECK_MEM(fdrv_ptr(&d, ipa(S2_CSW)), "USBS", 4);
    CHECK(!x.slot[1].ep[3].seen);
    CHECK_EQ(x.slot[1].ep[3].deq, ipa(S2_IN) + 16);
    CHECK_EQ(x.slot[1].ep[3].state, VX_EP_RUNNING);
}

TEST(vx_msc_stop_endpoint_on_slot_2) {
    u32 st;

    nak_td();
    /* DCI 3 holds a TRB the model took: Stop Endpoint gives it a Stopped event, then the completion */
    fdrv_post(&d, VX_TRB_STOP_EP, 0, 2u << 24 | 3u << 16);
    fdrv_db0(&d);
    CHECK_EQ(fdrv_events(&d, ev, 32), 2);
    CHECK_EQ(VX_TRB_TYPE(ev[0].ctrl), VX_TRB_EV_TRANSFER);
    CHECK_EQ(ev[0].status >> 24, VX_CC_STOPPED);
    CHECK_EQ(ev[0].status & 0xFFFFFF, 13);
    CHECK_EQ(ev[0].ctrl >> 16 & 0x1F, 3);
    CHECK_EQ(ev[0].ctrl >> 24, 2);
    CHECK_EQ(ev[0].param, ipa(S2_IN));
    CHECK_EQ(VX_TRB_TYPE(ev[1].ctrl), VX_TRB_EV_CMD_DONE);
    CHECK_EQ(ev[1].status >> 24, VX_CC_SUCCESS);
    CHECK_EQ(x.slot[1].ep[3].state, VX_EP_STOPPED);
    CHECK(!x.slot[1].ep[3].seen);
    vxhci_pump(&x, d.now_us += 10000); /* a stopped endpoint is left alone */
    CHECK_EQ(take(), 0);
    /* DCI 4 has nothing waiting: only the completion */
    st = fdrv_cmd(&d, VX_TRB_STOP_EP, 0, 2u << 24 | 4u << 16, NULL);
    CHECK_EQ(st, VX_CC_SUCCESS);
    CHECK_EQ(x.slot[1].ep[4].state, VX_EP_STOPPED);
    CHECK_EQ(nev, 0);
    /* an endpoint the slot never had */
    CHECK_EQ(fdrv_cmd(&d, VX_TRB_STOP_EP, 0, 2u << 24 | 5u << 16, NULL), VX_CC_EP_NOT_ENABLED);
    CHECK(!(x.usbsts & VX_STS_HCE));
}

TEST(vx_msc_hcrst_with_media_returns_to_the_start) {
    const u8 tur[6] = {0};

    drv(true);
    msc_configured();
    CHECK_EQ(cbw(tur, 6, 0, false, 0), VX_CC_SUCCESS);
    CHECK_EQ(msc.config, 1);
    CHECK_EQ(msc.state, 4);
    CHECK_EQ(x.slot[1].state, VX_SLOT_CONFIGURED);
    regw(VX_USBCMD, VX_CMD_HCRST);
    CHECK_EQ(reg(0x430), VX_PORTSC_ATTACHED_HS);
    CHECK_EQ(reg(0x420), VX_PORTSC_ATTACHED);
    CHECK(!x.slot[0].on);
    CHECK(!x.slot[1].on);
    CHECK_EQ(x.slot[1].ep[3].state, VX_EP_DISABLED);
    CHECK_EQ(msc.config, 0);
    CHECK_EQ(msc.state, 0);
    CHECK(x.msc == &msc); /* the media stays attached */
}
