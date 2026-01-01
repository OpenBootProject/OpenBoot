// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* The virtual xHCI: the register file (capabilities, run/reset, unknown offsets, the access log, MFINDEX) and the controller core
 * (port, command ring, event ring, slot and endpoint contexts) driven by a host "guest driver" over fake RAM. */
#include <pthread.h>
#include <sched.h>
#include <string.h>
#include "dbg_test.h"
#include "fake_xhci_drv.h"
#include "vinput.h"
#include "vkbd.h"
#include "vx_lock.h"
#include "vusb_dev.h"
#include "vxhci.h"

/* input_ring.c (linked for vinput.c) wants the debug CRC; no test here reads the key ring */
u32 dbg_crc32(u32 crc, const void *p, u64 n) { return crc; }

static struct vxhci x;
static struct vinput_page pg;
static u32 mem_calls;

static bool fake_rd(void *ctx, u64 ipa, void *dst, u32 len) { mem_calls++; return false; }
static bool fake_wr(void *ctx, u64 ipa, const void *src, u32 len) { mem_calls++; return false; }

static void fresh(void)
{
    static const struct vxhci_mem mem = {NULL, fake_rd, fake_wr};

    memset(&pg, 0, sizeof pg);
    vxhci_init(&x, &mem, NULL, &pg, 0);
}

TEST(vxhci_cap_registers) {
    fresh();
    CHECK_EQ(vxhci_read(&x, 0, 4, 0), 0x01100020);
    CHECK_EQ(vxhci_read(&x, 0, 1, 0), 0x20);
    CHECK_EQ(vxhci_read(&x, 2, 2, 0), 0x0110);
    CHECK_EQ(vxhci_read(&x, 0x04, 4, 0), 0x02000102);
    CHECK_EQ(vxhci_read(&x, 0x10, 4, 0), 0x20000081);
    CHECK_EQ(vxhci_read(&x, 0x14, 4, 0), 0x3000);
    CHECK_EQ(vxhci_read(&x, 0x18, 4, 0), 0x2000);
    CHECK_EQ(vxhci_read(&x, 0x28, 4, 0), 1);
    CHECK_EQ(vxhci_read(&x, 0x8000, 4, 0), 0x401);
    vxhci_write(&x, 0x8000, 4, 1 << 24, 0);
    CHECK_EQ(vxhci_read(&x, 0x8000, 4, 0), 0x01000401);
    CHECK_EQ(vxhci_read(&x, 0x8010, 4, 0), 0x02000002);
    CHECK_EQ(vxhci_read(&x, 0x8014, 4, 0), 0x20425355);
    CHECK_EQ(vxhci_read(&x, 0x8018, 4, 0), 0x201);
    CHECK_EQ(vxhci_read(&x, 0, 8, 0), 0x0200010201100020ULL);
    CHECK_EQ(pg.c.mmio_unknown, 0);
}

TEST(vxhci_run_and_hcrst) {
    fresh();
    CHECK(vxhci_read(&x, 0x24, 4, 0) & 1);
    CHECK(!(vxhci_read(&x, 0x24, 4, 0) & (1 << 11)));
    vxhci_write(&x, 0x20, 4, 1, 5000);
    CHECK(!(vxhci_read(&x, 0x24, 4, 5000) & 1));
    CHECK(pg.ms_t[VX_MS_RUN] != 0);
    CHECK_EQ(pg.ms_t[VX_MS_HCRST], 0);
    vxhci_write(&x, 0x20, 4, 2, 6000);
    CHECK_EQ(vxhci_read(&x, 0x20, 4, 6000), 0);
    CHECK(vxhci_read(&x, 0x24, 4, 6000) & 1);
    CHECK(pg.ms_t[VX_MS_HCRST] != 0);
    CHECK_EQ(vxhci_read(&x, 0x420, 4, 6000), 0x2A0);
    vxhci_write(&x, 0x420, 4, 0x10, 6000);
    CHECK_EQ(vxhci_read(&x, 0x420, 4, 6000), 0x2A0);
}

TEST(vxhci_unknown_offsets_raz_wi) {
    fresh();
    CHECK_EQ(vxhci_read(&x, 0x7000, 4, 0), 0);
    CHECK_EQ(pg.c.mmio_unknown, 1);
    vxhci_write(&x, 0x20, 2, 1, 0);
    CHECK_EQ(vxhci_read(&x, 0x20, 4, 0), 0);
    CHECK_EQ(pg.c.mmio_unknown, 2);
}

TEST(vxhci_mmio_log_first_32) {
    fresh();
    for (u32 i = 0; i < 40; i++) {
        if (i == 31)
            vxhci_write(&x, 0x28, 4, 7, 0);
        else
            vxhci_read(&x, i == 0 ? 0 : 4, 4, 0);
    }
    CHECK_EQ(pg.c.log_n, 32);
    CHECK_EQ(pg.log[0].off, 0);
    CHECK_EQ(pg.log[0].write, 0);
    CHECK_EQ(pg.log[0].val, 0x01100020);
    CHECK_EQ(pg.log[31].off, 0x28);
    CHECK_EQ(pg.log[31].write, 1);
    CHECK_EQ(pg.log[31].val, 7);
    CHECK_EQ(pg.c.mmio_reads, 39);
    CHECK_EQ(pg.c.mmio_writes, 1);
    CHECK(pg.ms_t[VX_MS_MMIO] != 0);
}

TEST(vxhci_mfindex_runs_only_when_running) {
    u64 a, b;

    fresh();
    a = vxhci_read(&x, 0x2000, 4, 100000);
    b = vxhci_read(&x, 0x2000, 4, 101000);
    CHECK_EQ(a, b);
    vxhci_write(&x, 0x20, 4, 1, 100000);
    a = vxhci_read(&x, 0x2000, 4, 200000);
    b = vxhci_read(&x, 0x2000, 4, 201000);
    CHECK_EQ((b - a) & 0x3FFF, 8);
    CHECK(a != b);
}

TEST(vxhci_reset_values_and_ro_bits) {
    fresh();
    CHECK_EQ(vxhci_read(&x, 0x2024, 4, 0), 0xFA0);
    CHECK_EQ(vxhci_read(&x, 0x38, 4, 0), 0);
    CHECK_EQ(vxhci_read(&x, 0x3C, 4, 0), 0);
    CHECK_EQ(vxhci_read(&x, 0x34, 4, 0), 0);
    CHECK_EQ(vxhci_read(&x, 0x58, 4, 0), 0);
    vxhci_write(&x, 0x38, 4, 0xFFFFFFFF, 0);
    CHECK_EQ(vxhci_read(&x, 0x38, 4, 0), 0);
    vxhci_write(&x, 0x04, 4, 0xFFFFFFFF, 0);
    vxhci_write(&x, 0x10, 4, 0xFFFFFFFF, 0);
    vxhci_write(&x, 0x14, 4, 0xFFFFFFFF, 0);
    CHECK_EQ(vxhci_read(&x, 0x04, 4, 0), 0x02000102);
    CHECK_EQ(vxhci_read(&x, 0x10, 4, 0), 0x20000081);
    CHECK_EQ(vxhci_read(&x, 0x14, 4, 0), 0x3000);
    vxhci_write(&x, 0x8000, 4, 0xFFFFFFFF, 0);
    CHECK_EQ(vxhci_read(&x, 0x8000, 4, 0), 0x01000401);
}

TEST(vxhci_hcrst_clears_register_file) {
    fresh();
    vxhci_write(&x, 0x58, 4, 0x3FF, 0);
    vxhci_write(&x, 0x2028, 4, 1, 0);
    vxhci_write(&x, 0x50, 8, 0x123456789ABCDEC0ULL, 0);
    vxhci_write(&x, 0x2038, 8, 0x123456789ABCDEF0ULL, 0);
    vxhci_write(&x, 0x2024, 4, 5, 0);
    CHECK_EQ(vxhci_read(&x, 0x58, 4, 0), 0x3FF);
    CHECK_EQ(vxhci_read(&x, 0x2038, 8, 0), 0x123456789ABCDEF0ULL);
    CHECK_EQ(vxhci_read(&x, 0x50, 8, 0), 0x123456789ABCDEC0ULL);
    vxhci_write(&x, 0x20, 4, 1, 1000);
    vxhci_write(&x, 0x20, 4, 2, 2000);
    CHECK_EQ(vxhci_read(&x, 0x58, 4, 2000), 0);
    CHECK_EQ(vxhci_read(&x, 0x2028, 4, 2000), 0);
    CHECK_EQ(vxhci_read(&x, 0x50, 8, 2000), 0);
    CHECK_EQ(vxhci_read(&x, 0x2038, 8, 2000), 0);
    CHECK_EQ(vxhci_read(&x, 0x2024, 4, 2000), 0xFA0);
    CHECK(vxhci_read(&x, 0x24, 4, 2000) & 1);
}

TEST(vxhci_stop_sets_hch_and_doorbells_count) {
    fresh();
    vxhci_write(&x, 0x20, 4, 1, 3000);
    CHECK(!(vxhci_read(&x, 0x24, 4, 3000) & 1));
    u64 t = pg.ms_t[VX_MS_RUN];
    vxhci_write(&x, 0x20, 4, 0, 9000000);
    CHECK(vxhci_read(&x, 0x24, 4, 9000000) & 1);
    CHECK_EQ(pg.ms_t[VX_MS_RUN], t);
    vxhci_write(&x, 0x3000, 4, 0, 0);
    vxhci_write(&x, 0x3004, 4, 0, 0);
    CHECK_EQ(pg.c.doorbells, 2);
}

/* The guest enabling the controller's SPI in the vGIC distributor is a milestone: Windows connected the interrupt, so the driver
 * got as far as resources. Only a write that sets the INTID's ISENABLER bit counts. */
TEST(vxhci_irq_enable_milestone) {
    fresh();
    pg.intid = 96; /* word 3 (offset 0x10C), bit 0 */
    vxhci_gicd_write(&x, 0x10C, 4, 0x2, 1000);          /* INTID 97 */
    vxhci_gicd_write(&x, 0x108, 4, 0xFFFFFFFF, 1000);   /* INTID 64-95 */
    vxhci_gicd_write(&x, 0x18C, 4, 0x1, 1000);          /* ICENABLER: disable, not enable */
    vxhci_gicd_write(&x, 0x10C, 1, 0x1, 1000);          /* not a word access */
    CHECK_EQ(pg.ms_t[VX_MS_IRQ_ENABLE], 0);
    vxhci_gicd_write(&x, 0x10C, 4, 0x1, 7000);
    CHECK_EQ(pg.ms_t[VX_MS_IRQ_ENABLE], 8); /* rel ms + 1 */
    vxhci_gicd_write(&x, 0x10C, 4, 0x1, 9000);          /* the first time counts */
    CHECK_EQ(pg.ms_t[VX_MS_IRQ_ENABLE], 8); /* rel ms + 1 */
    fresh();
    pg.intid = 96;
    vxhci_gicd_write(&x, 0x108, 8, 1ULL << 32, 3000);   /* a doubleword write covering words 2 and 3 */
    CHECK_EQ(pg.ms_t[VX_MS_IRQ_ENABLE], 4);
}

/* ---- the controller core, over fake_xhci_drv ---- */

static struct fdrv d;
static struct vusb_dev dev;
static struct vkbd kbd;
static const struct vusb_iface kbd_row = {1, 1, 1, 10, 8, vusb_kbd_report_desc, 65, &vkbd_ops, &kbd};
static struct vxhci_trb ev[64];

static void drv(u32 er_trbs)
{
    memset(&pg, 0, sizeof pg);
    vkbd_init(&kbd, &pg);
    CHECK(vusb_init(&dev, &kbd_row, 1, VUSB_PID_B2, &pg));
    fdrv_init(&d, &x, &dev, &pg, er_trbs);
}

static u32 started_er = 256; /* event ring entries; a test sets a small ring, then puts it back */

static void started(void)
{
    drv(started_er);
    CHECK(fdrv_start(&d));
    CHECK_EQ(fdrv_events(&d, ev, 64), 1); /* the port event of the attached device */
}

static u32 reg(u32 off)
{
    return (u32)vxhci_read(&x, off, 4, d.now_us);
}

static void regw(u32 off, u32 v)
{
    vxhci_write(&x, off, 4, v, d.now_us);
}

static u32 *inp(u32 byte_off)
{
    return (u32 *)(fdrv_ptr(&d, d.in_ctx) + byte_off);
}

static u32 *outp(u32 byte_off)
{
    return (u32 *)(fdrv_ptr(&d, d.out_ctx) + byte_off);
}

/* an input context with add flags, root port and EP0 MPS filled in; DCI n at 32 + 32 n */
static void in_ctx(u32 add, u32 drop, u32 root_port)
{
    memset(inp(0), 0, 33 * 32);
    inp(0)[0] = drop;
    inp(0)[1] = add;
    inp(32)[0] = 1u << 27 | 1u << 20; /* one context entry, full speed */
    inp(32)[1] = root_port << 16;
    inp(64)[1] = VX_EP_TYPE_CONTROL << 3 | 8u << 16;
    inp(64)[2] = (u32)(d.ipa + FDRV_TR) | 1;
    inp(64)[3] = (u32)((d.ipa + FDRV_TR) >> 32);
}

static void in_int_ep(u32 dci, u32 type)
{
    u32 *e = inp(32 + 32 * dci);

    e[0] = 10u << 16;
    e[1] = type << 3 | 8u << 16;
    e[2] = (u32)(d.ipa + FDRV_TR + 0x1000 * dci) | 1;
    e[3] = (u32)((d.ipa + FDRV_TR + 0x1000 * dci) >> 32);
}

/* the guest's SET_CONFIGURATION on EP0 (carries it over the transfer ring; here it goes straight to the device) */
static void dev_configure(void)
{
    struct vusb_setup s = {0x00, 9, 1, 0, 0};
    u8 b[8];
    u32 n = 0;

    CHECK_EQ(vusb_control(&dev, &s, b, &n, 0), VUSB_CTL_OK);
    CHECK(vusb_configured(&dev));
}

static u32 slot_cmd(u32 type, u64 param, u32 extra)
{
    return fdrv_cmd(&d, type, param, 1u << 24 | extra, NULL);
}

static void enabled_and_addressed(void)
{
    u32 slot;

    started();
    CHECK_EQ(fdrv_cmd(&d, VX_TRB_ENABLE_SLOT, 0, 0, &slot), VX_CC_SUCCESS);
    CHECK_EQ(slot, 1);
    fdrv_port_reset(&d);
    in_ctx(3, 0, 1);
    CHECK_EQ(slot_cmd(VX_TRB_ADDRESS_DEV, d.in_ctx, 0), VX_CC_SUCCESS);
}

static void configured(void)
{
    enabled_and_addressed();
    in_ctx(1 | 1u << 3, 0, 1);
    inp(32)[0] = 3u << 27;
    in_int_ep(3, VX_EP_TYPE_INT_IN);
    CHECK_EQ(slot_cmd(VX_TRB_CONFIGURE_EP, d.in_ctx, 0), VX_CC_SUCCESS);
}

TEST(vxhci_ipa_ok_bounds) {
    CHECK(vxhci_ipa_ok(0x1000, 0x1000, 0x1ff0, 0x10));
    CHECK(!vxhci_ipa_ok(0x1000, 0x1000, 0x1ff1, 0x10));
    CHECK(!vxhci_ipa_ok(0x1000, 0x1000, 0xfff, 1));
    CHECK(!vxhci_ipa_ok(0x1000, 0x1000, ~0ULL - 7, 16));
    CHECK(!vxhci_ipa_ok(0x1000, 0x1000, 0x1000, 0));
}

TEST(vxhci_reset_values_with_device) {
    drv(256);
    CHECK_EQ(reg(VX_PORTSC), 0x206E1);
    CHECK_EQ(reg(VX_IMOD), 0xFA0);
    CHECK(reg(VX_USBSTS) & VX_STS_HCH);
}

TEST(vxhci_run_reports_connected_port) {
    drv(256);
    CHECK(fdrv_start(&d));
    CHECK_EQ(fdrv_events(&d, ev, 64), 1);
    CHECK_EQ(VX_TRB_TYPE(ev[0].ctrl), VX_TRB_EV_PORT);
    CHECK_EQ(ev[0].param >> 24, 1);
    CHECK_EQ(ev[0].status >> 24, VX_CC_SUCCESS);
    CHECK(pg.ms_t[VX_MS_RUN] != 0);
    CHECK(reg(VX_USBSTS) & VX_STS_PCD);
}

TEST(vxhci_port_reset_enables) {
    started();
    fdrv_port_reset(&d);
    CHECK(reg(VX_PORTSC) & VX_PORTSC_PED);
    CHECK(reg(VX_PORTSC) & VX_PORTSC_PRC);
    CHECK(!(reg(VX_PORTSC) & VX_PORTSC_PR));
    CHECK_EQ(reg(VX_PORTSC) >> 5 & 0xF, 0);
    CHECK_EQ(reg(VX_PORTSC) >> 10 & 0xF, 1);
    CHECK(pg.ms_t[VX_MS_PORT_RESET] != 0);
    CHECK_EQ(fdrv_events(&d, ev, 64), 1);
    CHECK_EQ(VX_TRB_TYPE(ev[0].ctrl), VX_TRB_EV_PORT);
    regw(VX_PORTSC, VX_PORTSC_PRC | 1u << 17);
    CHECK(!(reg(VX_PORTSC) & (VX_PORTSC_PRC | 1u << 17)));
    regw(VX_PORTSC, 0);
    CHECK(reg(VX_PORTSC) & VX_PORTSC_PED);
    regw(VX_PORTSC, VX_PORTSC_PED);
    CHECK(!(reg(VX_PORTSC) & VX_PORTSC_PED));
}

TEST(vxhci_portsc_pp_ro_and_wake_bits_stored) {
    started();
    regw(VX_PORTSC, VX_PORTSC_WAKE);
    CHECK_EQ(reg(VX_PORTSC) & VX_PORTSC_WAKE, VX_PORTSC_WAKE);
    CHECK(reg(VX_PORTSC) & 1u << 9);
    regw(VX_PORTSC, 0);
    CHECK(reg(VX_PORTSC) & 1u << 9);
    CHECK_EQ(reg(VX_PORTSC) & VX_PORTSC_WAKE, 0);
}

TEST(vxhci_erstba_split_write_acts_on_high) {
    u64 *erst;

    drv(256);
    erst = (u64 *)fdrv_ptr(&d, d.erst);
    erst[0] = d.er;
    erst[1] = 256;
    regw(VX_ERSTSZ, 1);
    regw(VX_ERDP, (u32)d.er);
    regw(VX_ERDP + 4, (u32)(d.er >> 32));
    regw(VX_ERSTBA, (u32)d.erst);
    CHECK_EQ(d.erst_reads, 0);
    regw(VX_ERSTBA + 4, (u32)(d.erst >> 32));
    CHECK_EQ(d.erst_reads, 1);
}

TEST(vxhci_crcr_reads_crr_only) {
    drv(256);
    CHECK_EQ(reg(VX_CRCR), 0);
    regw(VX_CRCR, (u32)d.cr | 1);
    CHECK_EQ(reg(VX_CRCR), 0);
}

TEST(vxhci_noop_command_completes) {
    started();
    CHECK_EQ(fdrv_cmd(&d, VX_TRB_NOOP_CMD, 0, 0, NULL), VX_CC_SUCCESS);
    fdrv_post(&d, VX_TRB_NOOP_CMD, 0, 0);
    fdrv_db0(&d);
    CHECK_EQ(fdrv_events(&d, ev, 64), 1);
    CHECK_EQ(ev[0].param, d.cr + 16);
    CHECK_EQ(ev[0].ctrl & 1, 1);
    CHECK(reg(VX_CRCR) & 8);
}

TEST(vxhci_command_ring_link_toggles_cycle) {
    started();
    d.cr_trbs = 4; /* 3 TRBs and a Link with TC */
    for (u32 i = 0; i < 7; i++)
        CHECK_EQ(fdrv_cmd(&d, VX_TRB_NOOP_CMD, 0, 0, NULL), VX_CC_SUCCESS);
}

TEST(vxhci_command_ring_stop_posts_ring_stopped) {
    started();
    CHECK_EQ(fdrv_cmd(&d, VX_TRB_NOOP_CMD, 0, 0, NULL), VX_CC_SUCCESS);
    regw(VX_CRCR, 0x1000 | VX_CRCR_RCS); /* a pointer write while CRR is 1 changes nothing */
    CHECK_EQ(fdrv_events(&d, ev, 64), 0);
    CHECK(reg(VX_CRCR) & 8);
    regw(VX_CRCR, 4); /* CA */
    CHECK_EQ(fdrv_events(&d, ev, 64), 1);
    CHECK_EQ(ev[0].status >> 24, VX_CC_CMD_RING_STOPPED);
    CHECK_EQ(reg(VX_CRCR), 0);
}

TEST(vxhci_enable_slot_two_then_none) {
    u32 slot;

    started();
    CHECK_EQ(fdrv_cmd(&d, VX_TRB_ENABLE_SLOT, 0, 0, &slot), VX_CC_SUCCESS);
    CHECK_EQ(slot, 1);
    CHECK(pg.ms_t[VX_MS_SLOT] != 0);
    CHECK_EQ(fdrv_cmd(&d, VX_TRB_ENABLE_SLOT, 0, 0, &slot), VX_CC_SUCCESS); /* MaxSlots is 2 */
    CHECK_EQ(slot, 2);
    CHECK_EQ(fdrv_cmd(&d, VX_TRB_ENABLE_SLOT, 0, 0, NULL), VX_CC_NO_SLOTS);
}

TEST(vxhci_address_device_bsr) {
    started();
    fdrv_port_reset(&d);
    CHECK_EQ(fdrv_cmd(&d, VX_TRB_ENABLE_SLOT, 0, 0, NULL), VX_CC_SUCCESS);
    in_ctx(3, 0, 1);
    CHECK_EQ(slot_cmd(VX_TRB_ADDRESS_DEV, d.in_ctx, VX_TRB_BSR_DC), VX_CC_SUCCESS);
    CHECK_EQ(outp(0)[3] >> 27, 1);
    CHECK_EQ(outp(0)[3] & 0xFF, 0);
    CHECK_EQ(outp(32)[0] & 7, VX_EP_RUNNING);
    CHECK_EQ(pg.ms_t[VX_MS_ADDRESSED], 0);
    CHECK_EQ(slot_cmd(VX_TRB_ADDRESS_DEV, d.in_ctx, 0), VX_CC_SUCCESS);
    CHECK_EQ(outp(0)[3] >> 27, 2);
    CHECK_EQ(outp(0)[3] & 0xFF, 1);
    CHECK(pg.ms_t[VX_MS_ADDRESSED] != 0);
    CHECK_EQ(slot_cmd(VX_TRB_ADDRESS_DEV, d.in_ctx, 0), VX_CC_CONTEXT_STATE);
}

TEST(vxhci_address_device_wrong_port) {
    started();
    fdrv_port_reset(&d);
    CHECK_EQ(fdrv_cmd(&d, VX_TRB_ENABLE_SLOT, 0, 0, NULL), VX_CC_SUCCESS);
    in_ctx(3, 0, 2);
    CHECK_EQ(slot_cmd(VX_TRB_ADDRESS_DEV, d.in_ctx, 0), VX_CC_TRB_ERROR);
    in_ctx(1, 0, 1);
    CHECK_EQ(slot_cmd(VX_TRB_ADDRESS_DEV, d.in_ctx, 0), VX_CC_PARAMETER);
}

TEST(vxhci_address_device_needs_enabled_port) {
    started();
    CHECK_EQ(fdrv_cmd(&d, VX_TRB_ENABLE_SLOT, 0, 0, NULL), VX_CC_SUCCESS);
    in_ctx(3, 0, 1);
    CHECK_EQ(slot_cmd(VX_TRB_ADDRESS_DEV, d.in_ctx, 0), VX_CC_TRB_ERROR); /* PED is 0 until the port is reset */
}

TEST(vxhci_configure_endpoint_adds_ep1_in) {
    configured();
    CHECK_EQ(outp(0)[3] >> 27, 3);
    CHECK_EQ(outp(0)[0] >> 27, 3);
    CHECK_EQ(outp(32 * 3)[0] & 7, VX_EP_RUNNING);
    CHECK(pg.ms_t[VX_MS_EP_RUNNING] != 0);
    in_ctx(1u << 4, 0, 1);
    in_int_ep(4, VX_EP_TYPE_INT_IN);
    CHECK_EQ(slot_cmd(VX_TRB_CONFIGURE_EP, d.in_ctx, 0), VX_CC_PARAMETER);
    in_ctx(1u << 3, 0, 1);
    in_int_ep(3, 2); /* not an interrupt endpoint */
    CHECK_EQ(slot_cmd(VX_TRB_CONFIGURE_EP, d.in_ctx, 0), VX_CC_PARAMETER);
    CHECK_EQ(outp(0)[3] >> 27, 3); /* a refused command changes nothing */
    CHECK_EQ(slot_cmd(VX_TRB_CONFIGURE_EP, d.in_ctx, VX_TRB_BSR_DC), VX_CC_SUCCESS);
    CHECK_EQ(outp(0)[3] >> 27, 2);
    CHECK_EQ(outp(32 * 3)[0] & 7, VX_EP_DISABLED);
}

TEST(vxhci_configure_endpoint_drop_returns_to_addressed) {
    configured();
    in_ctx(0, 1u << 3, 1);
    CHECK_EQ(slot_cmd(VX_TRB_CONFIGURE_EP, d.in_ctx, 0), VX_CC_SUCCESS);
    CHECK_EQ(outp(0)[3] >> 27, 2);
    CHECK_EQ(outp(32 * 3)[0] & 7, VX_EP_DISABLED);
}

TEST(vxhci_configure_endpoint_needs_addressed_slot) {
    started();
    CHECK_EQ(fdrv_cmd(&d, VX_TRB_ENABLE_SLOT, 0, 0, NULL), VX_CC_SUCCESS);
    in_ctx(1u << 3, 0, 1);
    CHECK_EQ(slot_cmd(VX_TRB_CONFIGURE_EP, d.in_ctx, 0), VX_CC_CONTEXT_STATE);
}

TEST(vxhci_evaluate_context_updates_mps) {
    enabled_and_addressed();
    in_ctx(2, 0, 1);
    inp(64)[1] = VX_EP_TYPE_CONTROL << 3 | 8u << 16;
    CHECK_EQ(outp(32)[1] >> 16, 8); /* from Address Device */
    inp(64)[1] = VX_EP_TYPE_CONTROL << 3 | 64u << 16;
    CHECK_EQ(slot_cmd(VX_TRB_EVALUATE_CTX, d.in_ctx, 0), VX_CC_SUCCESS);
    CHECK_EQ(outp(32)[1] >> 16, 64);
    CHECK_EQ(outp(32)[1] >> 3 & 7, VX_EP_TYPE_CONTROL);
}

TEST(vxhci_evaluate_context_a0_takes_latency_and_target) {
    enabled_and_addressed();
    in_ctx(1, 0, 1);
    inp(32)[1] |= 0x1234;
    inp(32)[2] = 5u << 22;
    CHECK_EQ(slot_cmd(VX_TRB_EVALUATE_CTX, d.in_ctx, 0), VX_CC_SUCCESS);
    CHECK_EQ(outp(0)[1] & 0xFFFF, 0x1234);
    CHECK_EQ(outp(0)[2] >> 22, 5);
    CHECK_EQ(outp(0)[1] >> 16 & 0xFF, 1); /* the root port stays */
}

TEST(vxhci_reset_device_and_disable_slot) {
    enabled_and_addressed();
    CHECK_EQ(slot_cmd(VX_TRB_RESET_DEV, 0, 0), VX_CC_SUCCESS);
    CHECK_EQ(outp(0)[3] >> 27, 1);
    CHECK_EQ(outp(0)[3] & 0xFF, 0);
    CHECK_EQ(slot_cmd(VX_TRB_DISABLE_SLOT, 0, 0), VX_CC_SUCCESS);
    CHECK_EQ(slot_cmd(VX_TRB_ADDRESS_DEV, d.in_ctx, 0), VX_CC_SLOT_NOT_ENABLED);
}

TEST(vxhci_reset_device_disables_endpoints) {
    configured();
    dev_configure();
    CHECK_EQ(slot_cmd(VX_TRB_RESET_DEV, 0, 0), VX_CC_SUCCESS);
    CHECK_EQ(outp(32 * 3)[0] & 7, VX_EP_DISABLED);
    CHECK(!vusb_configured(&dev));
}

TEST(vxhci_get_port_bandwidth) {
    started();
    CHECK_EQ(fdrv_cmd(&d, VX_TRB_GET_PORT_BW, d.ipa + FDRV_MISC, 0, NULL), VX_CC_SUCCESS);
    CHECK_EQ(fdrv_ptr(&d, d.ipa + FDRV_MISC)[1], 90);
}

TEST(vxhci_unknown_command_trb_error) {
    started();
    CHECK_EQ(fdrv_cmd(&d, 22, 0, 0, NULL), VX_CC_TRB_ERROR);
    CHECK_EQ(pg.c.cmd_errors, 1);
}

TEST(vxhci_stop_endpoint_stops_and_restarts_by_doorbell) {
    configured();
    CHECK_EQ(slot_cmd(VX_TRB_STOP_EP, 0, 3u << 16), VX_CC_SUCCESS);
    CHECK_EQ(outp(32 * 3)[0] & 7, VX_EP_STOPPED);
    CHECK_EQ(slot_cmd(VX_TRB_STOP_EP, 0, 3u << 16), VX_CC_SUCCESS); /* already stopped */
    CHECK_EQ(slot_cmd(VX_TRB_STOP_EP, 0, 5u << 16), VX_CC_EP_NOT_ENABLED);
    regw(VX_DB1, 3);
    CHECK_EQ(outp(32 * 3)[0] & 7, VX_EP_RUNNING);
    regw(VX_DB1, 5); /* a disabled endpoint ignores it */
    CHECK_EQ(x.slot[0].ep[5].state, VX_EP_DISABLED);
}

TEST(vxhci_stop_endpoint_seen_trb_gets_stopped_event) {
    struct vxhci_trb *tr, e[2];
    u32 n;

    configured();
    tr = (struct vxhci_trb *)fdrv_ptr(&d, d.ipa + FDRV_TR + 0x3000);
    tr[0].param = d.ipa + FDRV_MISC;
    tr[0].status = 8;
    tr[0].ctrl = VX_TRB_NORMAL << 10 | 1;
    x.slot[0].ep[3].seen = true;
    fdrv_post(&d, VX_TRB_STOP_EP, 0, 1u << 24 | 3u << 16);
    fdrv_db0(&d);
    n = fdrv_events(&d, e, 2);
    CHECK_EQ(n, 2);
    CHECK_EQ(VX_TRB_TYPE(e[0].ctrl), VX_TRB_EV_TRANSFER);
    CHECK_EQ(e[0].status >> 24, VX_CC_STOPPED);
    CHECK_EQ(e[0].status & 0xFFFFFF, 8);
    CHECK_EQ(e[0].param, d.ipa + FDRV_TR + 0x3000);
    CHECK_EQ(e[0].ctrl >> 16 & 0x1F, 3);
    CHECK_EQ(VX_TRB_TYPE(e[1].ctrl), VX_TRB_EV_CMD_DONE);
    CHECK_EQ(e[1].status >> 24, VX_CC_SUCCESS);
    CHECK(!x.slot[0].ep[3].seen);
    CHECK_EQ(outp(32 * 3 + 8)[0], (u32)((d.ipa + FDRV_TR + 0x3000) | 1));
}

TEST(vxhci_reset_endpoint_and_set_dequeue) {
    configured();
    CHECK_EQ(slot_cmd(VX_TRB_RESET_EP, 0, 3u << 16), VX_CC_CONTEXT_STATE); /* running, not halted */
    x.slot[0].ep[3].state = VX_EP_HALTED;
    CHECK_EQ(slot_cmd(VX_TRB_SET_TR_DEQ, d.ipa + FDRV_MISC, 3u << 16), VX_CC_CONTEXT_STATE);
    CHECK_EQ(slot_cmd(VX_TRB_RESET_EP, 0, 3u << 16), VX_CC_SUCCESS);
    CHECK_EQ(x.slot[0].ep[3].state, VX_EP_STOPPED);
    CHECK_EQ(slot_cmd(VX_TRB_SET_TR_DEQ, (d.ipa + FDRV_MISC) | 1, 3u << 16), VX_CC_SUCCESS);
    CHECK_EQ(x.slot[0].ep[3].deq, d.ipa + FDRV_MISC);
    CHECK_EQ(x.slot[0].ep[3].dcs, 1);
    CHECK_EQ(outp(32 * 3 + 8)[0], (u32)((d.ipa + FDRV_MISC) | 1));
}

TEST(vxhci_hcrst_resets_controller_and_device) {
    configured();
    dev_configure();
    regw(VX_USBCMD, VX_CMD_HCRST);
    CHECK_EQ(reg(VX_PORTSC), 0x206E1);
    CHECK_EQ(x.slot[0].state, 0);
    CHECK(!x.slot[0].on);
    CHECK_EQ(x.slot[0].ep[3].state, VX_EP_DISABLED);
    CHECK_EQ(x.er_size, 0);
    CHECK(!vusb_configured(&dev));
}

TEST(vxhci_irq_line_follows_iman_inte) {
    started();
    CHECK(vxhci_irq(&x)); /* the port event is still unacknowledged */
    regw(VX_IMAN, VX_IMAN_IP | VX_IMAN_IE);
    CHECK(!vxhci_irq(&x));
    fdrv_post(&d, VX_TRB_NOOP_CMD, 0, 0);
    fdrv_post(&d, VX_TRB_NOOP_CMD, 0, 0);
    fdrv_db0(&d);
    CHECK(vxhci_irq(&x));
    regw(VX_IMAN, VX_IMAN_IP | VX_IMAN_IE);
    CHECK(!vxhci_irq(&x));
    /* consume one of the two events: EHB written 1 with one event left sets IP again */
    vxhci_write(&x, VX_ERDP, 8, (d.er + 2 * 16) | VX_ERDP_EHB, d.now_us);
    CHECK(vxhci_irq(&x));
    regw(VX_USBCMD, VX_CMD_RS);
    CHECK(!vxhci_irq(&x));
}

TEST(vxhci_event_ring_full_defers_work) {
    u32 n = 0;
    struct vxhci_trb *r;

    drv(16);
    CHECK(fdrv_start(&d));
    CHECK_EQ(fdrv_events(&d, ev, 64), 1); /* the port event; ERDP now at slot 1 */
    for (u32 i = 0; i < 20; i++)
        fdrv_post(&d, VX_TRB_NOOP_CMD, 0, 0);
    fdrv_db0(&d);
    r = (struct vxhci_trb *)fdrv_ptr(&d, d.er);
    while ((r[(d.er_idx + n) % 16].ctrl & 1) == (u32)(d.er_cyc ^ ((d.er_idx + n) >= 16)))
        n++;
    CHECK_EQ(n, 15);
    CHECK(pg.c.ev_full > 0);
    CHECK_EQ(x.cr_deq, d.cr + 15 * 16);
    CHECK_EQ(fdrv_events(&d, ev, 64), 15); /* the ERDP advance resumes the ring with no doorbell */
    CHECK_EQ(fdrv_events(&d, ev, 64), 5);
    CHECK_EQ(x.cr_deq, d.cr + 20 * 16);
}

TEST(vxhci_erdp_low_dword_write_resumes_work) {
    u32 idx;

    drv(16);
    CHECK(fdrv_start(&d));
    CHECK_EQ(fdrv_events(&d, ev, 64), 1);
    for (u32 i = 0; i < 20; i++)
        fdrv_post(&d, VX_TRB_NOOP_CMD, 0, 0);
    fdrv_db0(&d);
    CHECK_EQ(x.cr_deq, d.cr + 15 * 16);
    CHECK(reg(VX_ERDP) & VX_ERDP_EHB);
    idx = (d.er_idx + 15) % 16;
    regw(VX_ERDP, (u32)(d.er + (u64)idx * 16) | VX_ERDP_EHB); /* low dword alone: the high dword never changes */
    CHECK(!(reg(VX_ERDP) & VX_ERDP_EHB) || (x.iman & VX_IMAN_IP));
    CHECK_EQ(x.cr_deq, d.cr + 20 * 16);
}

TEST(vxhci_dma_outside_window_sets_hce) {
    started();
    d.wr_n = 0;
    vxhci_write(&x, VX_CRCR, 8, 0x10000000000ULL | VX_CRCR_RCS, d.now_us);
    fdrv_db0(&d);
    CHECK(reg(VX_USBSTS) & VX_STS_HCE);
    CHECK_EQ(pg.c.bad_dma, 1);
    CHECK(pg.ms_t[VX_MS_HCE] != 0);
    CHECK_EQ(d.wr_n, 0);
    d.rd_n = d.bad_n = 0;
    fdrv_db0(&d);
    CHECK_EQ(d.rd_n + d.bad_n + d.wr_n, 0);
    CHECK_EQ(pg.c.bad_dma, 1);
    regw(VX_USBCMD, VX_CMD_HCRST);
    CHECK(!(reg(VX_USBSTS) & VX_STS_HCE));
}

TEST(vxhci_dma_erst_segment_outside_sets_hce) {
    drv(256);
    d.er = 0x10000000000ULL;
    CHECK(!fdrv_start(&d));
    CHECK(reg(VX_USBSTS) & VX_STS_HCE);
    CHECK_EQ(pg.c.bad_dma, 1);
    CHECK_EQ(d.wr_n, 0);
}

TEST(vxhci_dma_erst_size_out_of_range_sets_hce) {
    drv(8);
    CHECK(!fdrv_start(&d));
    CHECK(reg(VX_USBSTS) & VX_STS_HCE);
}

TEST(vxhci_dma_dcbaa_entry_outside_sets_hce) {
    started();
    CHECK_EQ(fdrv_cmd(&d, VX_TRB_ENABLE_SLOT, 0, 0, NULL), VX_CC_SUCCESS);
    fdrv_port_reset(&d);
    ((u64 *)fdrv_ptr(&d, d.dcbaa))[1] = 0x10000000000ULL;
    in_ctx(3, 0, 1);
    d.wr_n = 0;
    CHECK_EQ(slot_cmd(VX_TRB_ADDRESS_DEV, d.in_ctx, 0), 0);
    CHECK(reg(VX_USBSTS) & VX_STS_HCE);
    CHECK_EQ(pg.c.bad_dma, 1);
    CHECK_EQ(d.wr_n, 0);
}

/* ---- transfers: EP0 control TDs, interrupt-IN reports, a Windows-like enumeration ---- */

static const u8 dev_desc[18] = {18, 1, 0x00, 0x02, 0, 0, 0, 64, 0x09, 0x12, 0x20, 0x0B, 0x00, 0x01, 1, 2, 0, 1};

static u32 xfer_events(struct vxhci_trb *e, u32 max)
{
    return fdrv_events(&d, e, max);
}

static struct vxhci_trb *ep0_trb(u32 idx)
{
    return (struct vxhci_trb *)fdrv_ptr(&d, d.ep0_tr) + idx;
}

TEST(xfer_get_device_descriptor_8_then_18) {
    struct vusb_setup s = {0x80, 6, 0x0100, 0, 8};
    u8 b[64];
    u32 len = 0;

    enabled_and_addressed();
    CHECK_EQ(fdrv_ctrl(&d, &s, b, &len, VX_TRB_ISP), VX_CC_SUCCESS);
    CHECK_EQ(len, 8);
    CHECK_MEM(b, dev_desc, 8);
    s.wLength = 18;
    CHECK_EQ(fdrv_ctrl(&d, &s, b, &len, VX_TRB_ISP), VX_CC_SUCCESS);
    CHECK_EQ(len, 18);
    CHECK_MEM(b, dev_desc, 18);
    CHECK_EQ(pg.c.xfers, 2);
    CHECK(pg.ms_t[VX_MS_DEV_DESC] != 0);
}

TEST(xfer_short_packet_on_data_stage) {
    struct vusb_setup s = {0x80, 6, 0x0200, 0, 255};
    u8 b[256];
    u32 len = 0;

    enabled_and_addressed();
    CHECK_EQ(fdrv_ctrl(&d, &s, b, &len, VX_TRB_ISP), VX_CC_SHORT_PACKET);
    CHECK_EQ(d.nev, 2);
    CHECK_EQ(d.ev[0].status >> 24, VX_CC_SHORT_PACKET);
    CHECK_EQ(d.ev[0].status & 0xFFFFFF, 221);
    CHECK_EQ(d.ev[0].param, d.ep0_tr + 16);
    CHECK_EQ(d.ev[1].status >> 24, VX_CC_SUCCESS);
    CHECK_EQ(d.ev[1].param, d.ep0_tr + 32);
    CHECK_EQ(len, 34);
}

TEST(xfer_stall_halts_ep0_and_recovers) {
    struct vusb_setup stall = {0x80, 6, 0x0600, 0, 10}, ok = {0x80, 6, 0x0100, 0, 18};
    u8 b[64];
    u32 len = 0;

    enabled_and_addressed();
    CHECK_EQ(fdrv_ctrl(&d, &stall, b, &len, 0), VX_CC_STALL);
    CHECK_EQ(d.nev, 1);
    CHECK_EQ(d.ev[0].param, d.ep0_tr + 16); /* on the Data TRB */
    CHECK_EQ(outp(32)[0] & 7, VX_EP_HALTED);
    CHECK_EQ(x.slot[0].ep[1].deq, d.ep0_tr + 32);   /* the TRB after the stalled one */
    CHECK_EQ(pg.c.stalls, 1);
    CHECK_EQ(pg.c.xfer_errors, 1);
    CHECK_EQ(fdrv_ctrl(&d, &ok, b, &len, 0), 0); /* a halted endpoint answers no doorbell */
    CHECK_EQ(slot_cmd(VX_TRB_RESET_EP, 0, 1u << 16), VX_CC_SUCCESS);
    CHECK_EQ(outp(32)[0] & 7, VX_EP_STOPPED);
    CHECK_EQ(slot_cmd(VX_TRB_SET_TR_DEQ, d.ep0_tr + (u64)d.ep0_idx * 16 | d.ep0_cyc, 1u << 16), VX_CC_SUCCESS);
    CHECK_EQ(fdrv_ctrl(&d, &ok, b, &len, 0), VX_CC_SUCCESS);
    CHECK_EQ(len, 18);
    CHECK_EQ(outp(32)[0] & 7, VX_EP_RUNNING);
}

TEST(xfer_incomplete_td_waits) {
    struct vxhci_trb e[4];

    enabled_and_addressed();
    fdrv_ep0_post(&d, VX_TRB_SETUP, 0x0012000001000680ULL, 8, VX_TRB_IDT | 3u << 16);
    fdrv_ep0_post(&d, VX_TRB_DATA, d.ipa + FDRV_BUF, 18, VX_TRB_DIR_IN);
    fdrv_ep0_post(&d, VX_TRB_STATUS, 0, 0, VX_TRB_IOC);
    ep0_trb(2)->ctrl ^= 1; /* the Status TRB is not yet on the ring: its cycle bit is the old one */
    fdrv_db1(&d, 1);
    CHECK_EQ(xfer_events(e, 4), 0);
    CHECK_EQ(x.slot[0].ep[1].deq, d.ep0_tr);
    ep0_trb(2)->ctrl ^= 1;
    fdrv_db1(&d, 1);
    CHECK_EQ(xfer_events(e, 4), 1);
    CHECK_EQ(e[0].status >> 24, VX_CC_SUCCESS);
    CHECK_EQ(x.slot[0].ep[1].deq, d.ep0_tr + 48);
    CHECK_MEM(fdrv_ptr(&d, d.ipa + FDRV_BUF), dev_desc, 18);
}

TEST(xfer_event_data_trb) {
    struct vxhci_trb e[4];

    enabled_and_addressed();
    fdrv_ep0_post(&d, VX_TRB_SETUP, 0x0012000001000680ULL, 8, VX_TRB_IDT | 3u << 16);
    fdrv_ep0_post(&d, VX_TRB_DATA, d.ipa + FDRV_BUF, 18, VX_TRB_DIR_IN | VX_TRB_CH);
    fdrv_ep0_post(&d, VX_TRB_EVDATA, 0xABCD, 0, VX_TRB_IOC);
    fdrv_ep0_post(&d, VX_TRB_STATUS, 0, 0, VX_TRB_IOC);
    fdrv_db1(&d, 1);
    CHECK_EQ(xfer_events(e, 4), 2);
    CHECK_EQ(VX_TRB_TYPE(e[0].ctrl), VX_TRB_EV_TRANSFER);
    CHECK(e[0].ctrl & VX_TRB_ED);
    CHECK_EQ(e[0].param, 0xABCD);
    CHECK_EQ(e[0].status & 0xFFFFFF, 18);
    CHECK_EQ(e[0].status >> 24, VX_CC_SUCCESS);
    CHECK(!(e[1].ctrl & VX_TRB_ED));
    CHECK_EQ(e[1].param, d.ep0_tr + 48);
}

/* guest-controlled lengths and shapes on EP0: the OUT data stage, and every TRB Error exit */
static u32 one_xfer_event(u32 *cc_out)
{
    struct vxhci_trb e[4];
    u32 n = xfer_events(e, 4);

    if (n)
        *cc_out = e[0].status >> 24;
    return n;
}

/* The TD shape of Windows usbxhci: every stage chained to an Event Data TRB, the Status Stage too (xHCI 4.11.2.2, 6.4.1.2.3).
 * G2 captured ten of these: one TD completed, then the Event Data TRB behind the Status was taken for a new TD and refused. */
TEST(xfer_status_stage_chained_to_event_data) {
    struct vxhci_trb e[8];

    enabled_and_addressed();
    fdrv_ep0_post(&d, VX_TRB_SETUP, 0x0012000001000680ULL, 8, VX_TRB_IDT | 3u << 16);
    fdrv_ep0_post(&d, VX_TRB_DATA, d.ipa + FDRV_BUF, 18, VX_TRB_DIR_IN | VX_TRB_CH);
    fdrv_ep0_post(&d, VX_TRB_EVDATA, 0x1111, 0, VX_TRB_CH | VX_TRB_IOC);
    fdrv_ep0_post(&d, VX_TRB_STATUS, 0, 0, VX_TRB_CH);
    fdrv_ep0_post(&d, VX_TRB_EVDATA, 0x2222, 0, VX_TRB_IOC);
    fdrv_db1(&d, 1);
    CHECK_EQ(xfer_events(e, 8), 2);
    CHECK_EQ(e[0].param, 0x1111);
    CHECK_EQ(e[0].status & 0xFFFFFF, 18);
    CHECK(e[0].ctrl & VX_TRB_ED);
    CHECK_EQ(e[1].param, 0x2222);
    CHECK_EQ(e[1].status & 0xFFFFFF, 0); /* the accumulator restarts after an Event Data TRB */
    CHECK_EQ(e[1].status >> 24, VX_CC_SUCCESS);
    CHECK(e[1].ctrl & VX_TRB_ED);
    CHECK_EQ(pg.c.xfer_errors, 0);
    CHECK_EQ(pg.c.xfers, 1);
    CHECK_EQ(x.slot[0].ep[1].deq, d.ep0_tr + 80);
    CHECK_EQ(outp(32)[0] & 7, VX_EP_RUNNING);
}

TEST(xfer_no_data_status_chained_to_event_data) {
    struct vxhci_trb e[8];

    enabled_and_addressed();
    fdrv_ep0_post(&d, VX_TRB_SETUP, 0x0000000000010900ULL | 0x0100000000000000ULL * 0, 8, VX_TRB_IDT);
    fdrv_ep0_post(&d, VX_TRB_STATUS, 0, 0, VX_TRB_DIR_IN | VX_TRB_CH);
    fdrv_ep0_post(&d, VX_TRB_EVDATA, 0x3333, 0, VX_TRB_IOC);
    fdrv_db1(&d, 1);
    CHECK_EQ(xfer_events(e, 8), 1);
    CHECK_EQ(e[0].param, 0x3333);
    CHECK_EQ(e[0].status >> 24, VX_CC_SUCCESS);
    CHECK_EQ(pg.c.xfer_errors, 0);
    CHECK_EQ(x.slot[0].ep[1].deq, d.ep0_tr + 48);
    CHECK(vusb_configured(&dev));
}

/* a Status Stage chained to something that is not an Event Data TRB is still a TRB Error */
TEST(xfer_status_chained_to_normal_is_trb_error) {
    u32 cc = 0;

    enabled_and_addressed();
    fdrv_ep0_post(&d, VX_TRB_SETUP, 0x0012000001000680ULL, 8, VX_TRB_IDT | 3u << 16);
    fdrv_ep0_post(&d, VX_TRB_DATA, d.ipa + FDRV_BUF, 18, VX_TRB_DIR_IN);
    fdrv_ep0_post(&d, VX_TRB_STATUS, 0, 0, VX_TRB_CH);
    fdrv_ep0_post(&d, VX_TRB_NORMAL, d.ipa + FDRV_BUF, 8, VX_TRB_IOC);
    fdrv_db1(&d, 1);
    CHECK_EQ(one_xfer_event(&cc), 1);
    CHECK_EQ(cc, VX_CC_TRB_ERROR);
    CHECK_EQ(outp(32)[0] & 7, VX_EP_HALTED);
}

/* a Link TRB in the middle of a TD, then the Status chained to its Event Data TRB; two TDs back to back */
TEST(xfer_link_inside_td_and_back_to_back_tds) {
    struct vxhci_trb e[8];

    enabled_and_addressed();
    fdrv_ep0_post(&d, VX_TRB_SETUP, 0x0012000001000680ULL, 8, VX_TRB_IDT | 3u << 16);
    fdrv_ep0_post(&d, VX_TRB_DATA, d.ipa + FDRV_BUF, 18, VX_TRB_DIR_IN | VX_TRB_CH);
    fdrv_ep0_post(&d, VX_TRB_LINK, d.ep0_tr + 0x100, 0, VX_TRB_CH);
    d.ep0_idx = 16;
    fdrv_ep0_post(&d, VX_TRB_STATUS, 0, 0, VX_TRB_CH);
    fdrv_ep0_post(&d, VX_TRB_EVDATA, 0x4444, 0, VX_TRB_IOC);
    fdrv_ep0_post(&d, VX_TRB_SETUP, 0x0012000001000680ULL, 8, VX_TRB_IDT | 3u << 16);
    fdrv_ep0_post(&d, VX_TRB_DATA, d.ipa + FDRV_BUF, 18, VX_TRB_DIR_IN | VX_TRB_CH);
    fdrv_ep0_post(&d, VX_TRB_STATUS, 0, 0, VX_TRB_CH);
    fdrv_ep0_post(&d, VX_TRB_EVDATA, 0x5555, 0, VX_TRB_IOC);
    fdrv_db1(&d, 1);
    CHECK_EQ(xfer_events(e, 8), 2);
    CHECK_EQ(e[0].param, 0x4444);
    CHECK_EQ(e[1].param, 0x5555);
    CHECK_EQ(pg.c.xfers, 2);
    CHECK_EQ(pg.c.xfer_errors, 0);
}

/* ---- the trace ring ---- */

TEST(trace_records_refused_td_with_site_and_first_refusal) {
    struct vinput_trace *tr;

    enabled_and_addressed();
    tr = &pg.tr;
    CHECK_EQ(tr->refused, 0);
    CHECK_EQ(tr->first.kind, 0);
    CHECK_EQ(tr->n, 4); /* the port event, Enable Slot, the port reset's event, Address Device */
    CHECK_EQ(tr->r[1].kind, VXT_CMD);
    CHECK_EQ(VX_TRB_TYPE(tr->r[1].d[3]), VX_TRB_ENABLE_SLOT);
    CHECK_EQ(tr->r[1].cc, VX_CC_SUCCESS);
    /* an Event Data TRB where a TD should start: the shape G2 died on */
    fdrv_ep0_post(&d, VX_TRB_EVDATA, 0xABCD, 0, VX_TRB_IOC);
    fdrv_db1(&d, 1);
    CHECK_EQ(tr->refused, 1);
    CHECK_EQ(tr->first.kind, VXT_XFER);
    CHECK_EQ(tr->first.site, VXS_TD_FIRST);
    CHECK_EQ(tr->first.cc, VX_CC_TRB_ERROR);
    CHECK_EQ(tr->first.d[0], 0xABCD);
    CHECK_EQ(VX_TRB_TYPE(tr->first.d[3]), VX_TRB_EVDATA);
    CHECK_EQ(tr->r[(tr->n - 2) % VINPUT_TRACE_SLOTS].site, VXS_TD_FIRST);
    CHECK_EQ(tr->r[(tr->n - 1) % VINPUT_TRACE_SLOTS].kind, VXT_EVENT); /* its TRB Error event, newest */
    CHECK_EQ(tr->r[(tr->n - 1) % VINPUT_TRACE_SLOTS].cc, VX_CC_TRB_ERROR);
}

TEST(trace_refusal_inside_td_logs_setup_then_trb) {
    struct vinput_trace *tr;
    u32 n;

    enabled_and_addressed();
    tr = &pg.tr;
    fdrv_ep0_post(&d, VX_TRB_SETUP, 0x0012000001000680ULL, 8, VX_TRB_IDT | 3u << 16);
    fdrv_ep0_post(&d, VX_TRB_NORMAL, d.ipa + FDRV_BUF, 18, 0);
    fdrv_ep0_post(&d, VX_TRB_STATUS, 0, 0, VX_TRB_IOC);
    n = tr->n;
    fdrv_db1(&d, 1);
    CHECK_EQ(tr->n, n + 3);
    CHECK_EQ(tr->r[n % VINPUT_TRACE_SLOTS].kind, VXT_XFER);
    CHECK_EQ(tr->r[n % VINPUT_TRACE_SLOTS].cc, 0); /* the Setup TRB ahead of the refusal */
    CHECK_EQ(tr->r[n % VINPUT_TRACE_SLOTS].d[0], 0x01000680);
    CHECK_EQ(tr->r[(n + 1) % VINPUT_TRACE_SLOTS].site, VXS_TD_NORMAL_FIRST);
    CHECK_EQ(tr->first.site, VXS_TD_NORMAL_FIRST);
}

TEST(trace_records_refused_commands_and_a_stall) {
    struct vinput_trace *tr;
    struct vusb_setup bad = {0x80, 6, 0x0600, 0, 10};
    u8 b[16];
    u32 len = 0;

    enabled_and_addressed();
    tr = &pg.tr;
    CHECK_EQ(slot_cmd(VX_TRB_ADDRESS_DEV, d.in_ctx, 0), VX_CC_CONTEXT_STATE); /* the slot is Addressed already */
    CHECK_EQ(tr->first.kind, VXT_CMD);
    CHECK_EQ(tr->first.site, VXS_CMD_ADDR_STATE);
    CHECK_EQ(tr->first.cc, VX_CC_CONTEXT_STATE);
    CHECK_EQ(fdrv_ctrl(&d, &bad, b, &len, 0), VX_CC_STALL);
    CHECK_EQ(tr->refused, 1); /* the device's Stall is no refusal (counted in `stalls`) */
    CHECK_EQ(tr->first.site, VXS_CMD_ADDR_STATE); /* the first one stays */
    CHECK_EQ(tr->r[(tr->n - 2) % VINPUT_TRACE_SLOTS].site, VXS_TD_STALL);
}

TEST(trace_ring_wraps_and_keeps_the_first_refusal) {
    struct vinput_trace *tr;

    enabled_and_addressed();
    tr = &pg.tr;
    CHECK_EQ(slot_cmd(VX_TRB_ADDRESS_DEV, d.in_ctx, 0), VX_CC_CONTEXT_STATE);
    for (u32 i = 0; i < 70; i++)
        CHECK_EQ(fdrv_cmd(&d, VX_TRB_NOOP_CMD, 0, 0, NULL), VX_CC_SUCCESS);
    CHECK(tr->n > 2 * VINPUT_TRACE_SLOTS);
    CHECK_EQ(tr->refused, 1);
    CHECK_EQ(tr->first.site, VXS_CMD_ADDR_STATE);
    for (u32 i = 0; i < VINPUT_TRACE_SLOTS; i++) {
        const struct vinput_trace_rec *r = &tr->r[i];

        CHECK_EQ(r->kind, VXT_CMD); /* the last 32 entries are all No Op commands */
        CHECK_EQ(r->seq % VINPUT_TRACE_SLOTS, i); /* every slot holds the entry whose index maps to it */
        CHECK(r->seq >= (u16)(tr->n - VINPUT_TRACE_SLOTS));
    }
}

TEST(trace_keeps_no_command_completions_or_interrupt_events) {
    struct vinput_trace *tr;
    u32 n;

    configured();
    tr = &pg.tr;
    dev_configure();
    n = tr->n;
    fdrv_in_put(&d, 1, 8, VX_TRB_IOC);
    { struct vkbd_event pr = {0x04, 1}; vkbd_apply(&kbd, &pr, 1); }
    fdrv_db1(&d, 3);
    CHECK(pg.c.reports_done > 0 || pg.c.events > 0);
    CHECK_EQ(tr->n, n); /* the report's Transfer Event is on DCI 3: not traced */
}

TEST(xfer_set_report_out_data_reaches_device) {
    struct vusb_setup s = {0x21, 9, 0x0200, 0, 1};
    u8 led = 0x02;
    u32 len = 1;

    enabled_and_addressed();
    CHECK_EQ(fdrv_ctrl(&d, &s, &led, &len, 0), VX_CC_SUCCESS);
    CHECK_EQ(pg.c.leds, 2);
    CHECK_EQ(pg.c.led_reports, 1);
}

TEST(xfer_set_report_out_data_immediate) {
    u32 cc = 0;

    enabled_and_addressed();
    fdrv_ep0_post(&d, VX_TRB_SETUP, 0x0001000002000921ULL, 8, VX_TRB_IDT | 2u << 16);
    fdrv_ep0_post(&d, VX_TRB_DATA, 0x05, 1, VX_TRB_IDT); /* OUT, the byte is in the TRB */
    fdrv_ep0_post(&d, VX_TRB_STATUS, 0, 0, VX_TRB_IOC | VX_TRB_DIR_IN);
    fdrv_db1(&d, 1);
    CHECK_EQ(one_xfer_event(&cc), 1);
    CHECK_EQ(cc, VX_CC_SUCCESS);
    CHECK_EQ(pg.c.leds, 5);
}

TEST(xfer_out_data_over_512_is_trb_error) {
    u32 cc = 0;

    enabled_and_addressed();
    fdrv_ep0_post(&d, VX_TRB_SETUP, 0x0201000002000921ULL, 8, VX_TRB_IDT | 2u << 16);
    fdrv_ep0_post(&d, VX_TRB_DATA, d.ipa + FDRV_BUF, 513, 0);
    fdrv_ep0_post(&d, VX_TRB_STATUS, 0, 0, VX_TRB_IOC | VX_TRB_DIR_IN);
    d.rd_n = 0;
    fdrv_db1(&d, 1);
    CHECK_EQ(one_xfer_event(&cc), 1);
    CHECK_EQ(cc, VX_CC_TRB_ERROR);
    CHECK_EQ(outp(32)[0] & 7, VX_EP_HALTED);
    CHECK_EQ(pg.c.led_reports, 0);
}

TEST(xfer_out_data_two_trbs_over_512_is_trb_error) {
    u32 cc = 0;

    enabled_and_addressed();
    fdrv_ep0_post(&d, VX_TRB_SETUP, 0x0201000002000921ULL, 8, VX_TRB_IDT | 2u << 16);
    fdrv_ep0_post(&d, VX_TRB_DATA, d.ipa + FDRV_BUF, 300, VX_TRB_CH);
    fdrv_ep0_post(&d, VX_TRB_NORMAL, d.ipa + FDRV_BUF, 300, 0);
    fdrv_ep0_post(&d, VX_TRB_STATUS, 0, 0, VX_TRB_IOC | VX_TRB_DIR_IN);
    fdrv_db1(&d, 1);
    CHECK_EQ(one_xfer_event(&cc), 1);
    CHECK_EQ(cc, VX_CC_TRB_ERROR);
    CHECK_EQ(outp(32)[0] & 7, VX_EP_HALTED);
    CHECK_EQ(pg.c.led_reports, 0);
}

TEST(xfer_setup_without_idt_is_trb_error) {
    u32 cc = 0;

    enabled_and_addressed();
    fdrv_ep0_post(&d, VX_TRB_SETUP, 0x0012000001000680ULL, 8, 3u << 16);
    fdrv_ep0_post(&d, VX_TRB_STATUS, 0, 0, VX_TRB_IOC);
    fdrv_db1(&d, 1);
    CHECK_EQ(one_xfer_event(&cc), 1);
    CHECK_EQ(cc, VX_CC_TRB_ERROR);
    CHECK_EQ(outp(32)[0] & 7, VX_EP_HALTED);
}

TEST(xfer_normal_first_in_data_stage_is_trb_error) {
    u32 cc = 0;

    enabled_and_addressed();
    fdrv_ep0_post(&d, VX_TRB_SETUP, 0x0012000001000680ULL, 8, VX_TRB_IDT | 3u << 16);
    fdrv_ep0_post(&d, VX_TRB_NORMAL, d.ipa + FDRV_BUF, 18, 0);
    fdrv_ep0_post(&d, VX_TRB_STATUS, 0, 0, VX_TRB_IOC);
    fdrv_db1(&d, 1);
    CHECK_EQ(one_xfer_event(&cc), 1);
    CHECK_EQ(cc, VX_CC_TRB_ERROR);
    CHECK_EQ(outp(32)[0] & 7, VX_EP_HALTED);
}

TEST(xfer_in_data_with_idt_is_trb_error) {
    u32 cc = 0;

    enabled_and_addressed();
    fdrv_ep0_post(&d, VX_TRB_SETUP, 0x0012000001000680ULL, 8, VX_TRB_IDT | 3u << 16);
    fdrv_ep0_post(&d, VX_TRB_DATA, d.ipa + FDRV_BUF, 8, VX_TRB_DIR_IN | VX_TRB_IDT);
    fdrv_ep0_post(&d, VX_TRB_STATUS, 0, 0, VX_TRB_IOC);
    fdrv_db1(&d, 1);
    CHECK_EQ(one_xfer_event(&cc), 1);
    CHECK_EQ(cc, VX_CC_TRB_ERROR);
    CHECK_EQ(outp(32)[0] & 7, VX_EP_HALTED);
}

TEST(xfer_td_of_16_trbs_without_status_is_trb_error) {
    u32 cc = 0;

    enabled_and_addressed();
    fdrv_ep0_post(&d, VX_TRB_SETUP, 0x0012000001000680ULL, 8, VX_TRB_IDT | 3u << 16);
    for (u32 i = 0; i < 15; i++)
        fdrv_ep0_post(&d, VX_TRB_DATA, d.ipa + FDRV_BUF, 1, VX_TRB_DIR_IN | VX_TRB_CH);
    fdrv_db1(&d, 1);
    CHECK_EQ(one_xfer_event(&cc), 1);
    CHECK_EQ(cc, VX_CC_TRB_ERROR);
    CHECK_EQ(outp(32)[0] & 7, VX_EP_HALTED);
}

TEST(xfer_td_of_16_trbs_ending_in_chained_status_is_trb_error) {
    u32 cc = 0;

    enabled_and_addressed();
    fdrv_ep0_post(&d, VX_TRB_SETUP, 0x0012000001000680ULL, 8, VX_TRB_IDT | 3u << 16);
    for (u32 i = 0; i < 14; i++)
        fdrv_ep0_post(&d, VX_TRB_DATA, d.ipa + FDRV_BUF, 1, VX_TRB_DIR_IN | VX_TRB_CH);
    fdrv_ep0_post(&d, VX_TRB_STATUS, 0, 0, VX_TRB_CH); /* the 16th TRB: the Event Data it chains to would be the 17th */
    fdrv_ep0_post(&d, VX_TRB_EVDATA, 0x6666, 0, VX_TRB_IOC);
    fdrv_db1(&d, 1);
    CHECK_EQ(one_xfer_event(&cc), 1);
    CHECK_EQ(cc, VX_CC_TRB_ERROR);
    CHECK_EQ(pg.tr.first.site, VXS_TD_LONG);
    CHECK_EQ(outp(32)[0] & 7, VX_EP_HALTED);
}

TEST(xfer_in_chain_of_four_with_ch_on_last_is_trb_error) {
    u32 cc = 0;

    configured();
    for (u32 i = 0; i < 4; i++)
        fdrv_in_put(&d, 1, 8, VX_TRB_CH);
    { struct vkbd_event pr = {0x04, 1}; vkbd_apply(&kbd, &pr, 1); }
    fdrv_db1(&d, 3);
    CHECK_EQ(one_xfer_event(&cc), 1);
    CHECK_EQ(cc, VX_CC_TRB_ERROR);
}

TEST(xfer_in_normal_with_idt_is_trb_error) {
    u32 cc = 0;

    configured();
    fdrv_in_put(&d, 1, 8, VX_TRB_IDT | VX_TRB_IOC);
    { struct vkbd_event pr = {0x04, 1}; vkbd_apply(&kbd, &pr, 1); }
    fdrv_db1(&d, 3);
    CHECK_EQ(one_xfer_event(&cc), 1);
    CHECK_EQ(cc, VX_CC_TRB_ERROR);
}

TEST(xfer_in_chain_of_two_one_event_on_last) {
    struct vxhci_trb e[4];

    configured();
    dev_configure();
    fdrv_in_put(&d, 1, 4, VX_TRB_CH);
    fdrv_in_put(&d, 1, 8, VX_TRB_IOC);
    { struct vkbd_event pr = {0x04, 1}; vkbd_apply(&kbd, &pr, 1); }
    fdrv_db1(&d, 3);
    CHECK_EQ(xfer_events(e, 4), 1);
    CHECK_EQ(e[0].status >> 24, VX_CC_SHORT_PACKET); /* 4 bytes into the first TRB, residual 12 - 4 on the last */
}

TEST(xfer_td_completes_after_erdp_write_on_full_ring) {
    struct vxhci_trb e[16];
    u32 slot, n;

    drv(16);
    CHECK(fdrv_start(&d));
    CHECK_EQ(fdrv_events(&d, ev, 64), 1);
    CHECK_EQ(fdrv_cmd(&d, VX_TRB_ENABLE_SLOT, 0, 0, &slot), VX_CC_SUCCESS);
    fdrv_port_reset(&d);
    CHECK_EQ(fdrv_events(&d, ev, 64), 1);
    in_ctx(3, 0, 1);
    CHECK_EQ(slot_cmd(VX_TRB_ADDRESS_DEV, d.in_ctx, 0), VX_CC_SUCCESS);
    for (u32 i = 0; i < 20; i++)
        fdrv_post(&d, VX_TRB_NOOP_CMD, 0, 0);
    fdrv_db0(&d); /* fills the 16-entry event ring */
    fdrv_ep0_post(&d, VX_TRB_SETUP, 0x0012000001000680ULL, 8, VX_TRB_IDT | 3u << 16);
    fdrv_ep0_post(&d, VX_TRB_DATA, d.ipa + FDRV_BUF, 18, VX_TRB_DIR_IN);
    fdrv_ep0_post(&d, VX_TRB_STATUS, 0, 0, VX_TRB_IOC);
    fdrv_db1(&d, 1);
    CHECK_EQ(x.slot[0].ep[1].deq, d.ep0_tr); /* no room for the events: nothing done yet */
    n = fdrv_events(&d, e, 16);      /* the ERDP write retries the waiting transfer */
    CHECK(n > 0);
    n = fdrv_events(&d, e, 16);
    CHECK(n >= 1);
    CHECK_EQ(x.slot[0].ep[1].deq, d.ep0_tr + 48);
    CHECK_MEM(fdrv_ptr(&d, d.ipa + FDRV_BUF), dev_desc, 18);
}

TEST(xfer_set_configuration_marks_configured) {
    struct vusb_setup s = {0x00, 9, 1, 0, 0};
    u8 b[8];
    u32 len = 0;

    enabled_and_addressed();
    CHECK_EQ(fdrv_ctrl(&d, &s, b, &len, 0), VX_CC_SUCCESS);
    CHECK(vusb_configured(&dev));
    CHECK(pg.ms_t[VX_MS_CONFIGURED] != 0);
}

TEST(enumerate_like_windows) {
    static const u32 reached[] = {VX_MS_RUN, VX_MS_PORT_RESET, VX_MS_SLOT, VX_MS_ADDRESSED, VX_MS_DEV_DESC, VX_MS_CONFIGURED,
                                  VX_MS_REPORT_DESC, VX_MS_EP_RUNNING, VX_MS_FIRST_IN};

    drv(256);
    CHECK(fdrv_enumerate(&d));
    CHECK_EQ(x.slot[0].state, VX_SLOT_CONFIGURED);
    CHECK_EQ(pg.c.cmd_errors, 0);
    CHECK_EQ(pg.c.xfer_errors, 0);
    CHECK_EQ(d.bad_n, 0);
    for (u32 i = 0; i < sizeof reached / sizeof *reached; i++)
        CHECK(pg.ms_t[reached[i]] != 0);
    CHECK_EQ(pg.ms_t[VX_MS_FIRST_REPORT], 0);
    CHECK_EQ(pg.c.in_trbs, 1); /* only the TRB at the dequeue is the waiting one */
}

/* the whole host sequence again with every TD in the Windows shape (Event Data TRBs after the data and the Status stage) */
TEST(enumerate_like_windows_with_event_data_trbs) {
    drv(256);
    d.win = true;
    CHECK(fdrv_enumerate(&d));
    CHECK_EQ(x.slot[0].state, VX_SLOT_CONFIGURED);
    CHECK_EQ(pg.c.cmd_errors, 0);
    CHECK_EQ(pg.c.xfer_errors, 0);
    CHECK_EQ(pg.c.stalls, 0);
    CHECK(pg.ms_t[VX_MS_FIRST_IN] != 0);
}

TEST(enumerate_then_injected_tap_delivers_two_reports) {
    static const struct vkbd_event down = {0x04, 1}, up = {0x04, 0};
    static const u8 want[2][8] = {{0, 0, 4, 0, 0, 0, 0, 0}, {0}};
    u8 rep[4][8];

    drv(256);
    CHECK(fdrv_enumerate(&d));
    vkbd_apply(&kbd, &down, 1);
    vkbd_apply(&kbd, &up, 1);
    vxhci_pump(&x, d.now_us += 10000);
    CHECK_EQ(fdrv_take_in(&d, rep, 4), 2);
    CHECK_MEM(rep[0], want[0], 8);
    CHECK_MEM(rep[1], want[1], 8);
    CHECK(pg.ms_t[VX_MS_FIRST_REPORT] != 0);
    CHECK_EQ(pg.c.reports_done, 2);
}

TEST(xfer_in_trb_larger_than_report_short) {
    static const struct vkbd_event down = {0x04, 1};
    struct vxhci_trb e[4];
    const u8 *buf = fdrv_ptr(&d, d.ipa + FDRV_REP);

    configured();
    dev_configure();
    vkbd_apply(&kbd, &down, 1);
    fdrv_post_in(&d, 1, 64, VX_TRB_ISP);
    CHECK_EQ(xfer_events(e, 4), 1);
    CHECK_EQ(e[0].status >> 24, VX_CC_SHORT_PACKET);
    CHECK_EQ(e[0].status & 0xFFFFFF, 56);
    CHECK_EQ(buf[2], 4);
    for (u32 i = 8; i < 64; i++)
        CHECK_EQ(buf[i], 0);
}

TEST(vxhci_stop_ep_with_pending_in_trb) {
    static const struct vkbd_event down = {0x04, 1}, up = {0x04, 0};
    struct vxhci_trb e[4];
    const u8 *buf = fdrv_ptr(&d, d.ipa + FDRV_REP);
    u32 wr;

    configured();
    dev_configure();
    fdrv_post_in(&d, 1, 8, VX_TRB_IOC | VX_TRB_ISP);
    CHECK(x.slot[0].ep[3].seen);
    CHECK_EQ(xfer_events(e, 4), 0);
    fdrv_post(&d, VX_TRB_STOP_EP, 0, 1u << 24 | 3u << 16);
    fdrv_db0(&d);
    CHECK_EQ(xfer_events(e, 4), 2);
    CHECK_EQ(VX_TRB_TYPE(e[0].ctrl), VX_TRB_EV_TRANSFER);
    CHECK_EQ(e[0].status >> 24, VX_CC_STOPPED);
    CHECK_EQ(e[0].status & 0xFFFFFF, 8);
    CHECK_EQ(e[0].param, d.in_tr);
    CHECK_EQ(VX_TRB_TYPE(e[1].ctrl), VX_TRB_EV_CMD_DONE);
    CHECK_EQ(e[1].status >> 24, VX_CC_SUCCESS);
    CHECK_EQ(outp(32 * 3)[0] & 7, VX_EP_STOPPED);
    CHECK_EQ(outp(32 * 3 + 8)[0], (u32)(d.in_tr | 1));
    CHECK_EQ(x.slot[0].ep[3].deq, d.in_tr);
    vkbd_apply(&kbd, &down, 1);
    wr = d.wr_n;
    vxhci_pump(&x, d.now_us += 10000);
    CHECK_EQ(d.wr_n, wr);
    fdrv_db1(&d, 3);
    CHECK_EQ(outp(32 * 3)[0] & 7, VX_EP_RUNNING);
    CHECK_EQ(xfer_events(e, 4), 1);
    CHECK_EQ(e[0].status >> 24, VX_CC_SUCCESS);
    CHECK_EQ(e[0].param, d.in_tr);
    CHECK_EQ(buf[2], 4);
    vkbd_apply(&kbd, &up, 1);
    fdrv_post_in(&d, 1, 8, VX_TRB_IOC | VX_TRB_ISP);
    CHECK_EQ(xfer_events(e, 4), 1);
    CHECK_EQ(e[0].param, d.in_tr + 16);
    CHECK_EQ(buf[64 + 2], 0);
    CHECK_EQ(pg.c.reports, 2);
    CHECK_EQ(pg.c.reports_done, 2);
}

/* ---- interrupt-IN TDs in the Windows shape. G2 run 2: Windows queued Normal (CH) + Event Data (IOC) on DCI 3; the Event Data TRB
 * `28f6fca3 ffffd00c 00000000 00001c21` was refused as a TRB Error and the slot disabled. xHCI 4.11.5.2: the Event Data TRB makes
 * the Transfer Event (ED=1, TRB Pointer = its parameter, length = bytes since the last Event Data TRB); the Normal TRB makes none
 * unless it has IOC/ISP itself. ---- */

#define RUN2_ED 0xffffd00c28f6fca3ULL

static const u8 *in_buf(u32 trb) { return fdrv_ptr(&d, d.ipa + FDRV_REP + (u64)trb * 64); }

static void key_press(u8 usage, bool down)
{
    struct vkbd_event pr = {usage, down};

    vkbd_apply(&kbd, &pr, 1);
}

/* the run-2 TD: a Normal TRB with CH, the Event Data TRB with IOC and the cookie of the capture */
static void in_td_run2(u32 len, u32 normal_flags)
{
    fdrv_in_put(&d, 1, len, VX_TRB_CH | normal_flags);
    fdrv_in_raw(&d, VX_TRB_EVDATA, RUN2_ED, 0, VX_TRB_IOC);
}

static void check_ed_event(const struct vxhci_trb *e, u64 param, u32 cc, u32 length)
{
    CHECK_EQ(VX_TRB_TYPE(e->ctrl), VX_TRB_EV_TRANSFER);
    CHECK_EQ(VX_TRB_EP(e->ctrl), 3);
    CHECK(e->ctrl & VX_TRB_ED);
    CHECK_EQ(e->param, param);
    CHECK_EQ(e->status >> 24, cc);
    CHECK_EQ(e->status & 0xFFFFFF, length);
}

TEST(in_td_normal_chained_to_event_data_waits_then_completes) {
    struct vxhci_trb e[4];

    configured();
    dev_configure();
    in_td_run2(8, 0);
    fdrv_db1(&d, 3);
    CHECK_EQ(xfer_events(e, 4), 0); /* no key yet: the TD waits, nothing consumed, no error */
    CHECK_EQ(pg.c.xfer_errors, 0);
    CHECK_EQ(pg.tr.refused, 0);
    CHECK_EQ(outp(32 * 3)[0] & 7, VX_EP_RUNNING);
    CHECK_EQ(x.slot[0].ep[3].deq, d.in_tr);
    CHECK(x.slot[0].ep[3].seen);
    regw(VX_IMAN, VX_IMAN_IP | VX_IMAN_IE);
    CHECK(!vxhci_irq(&x));
    key_press(0x04, true);
    vxhci_pump(&x, d.now_us += 10000);
    CHECK(vxhci_irq(&x));
    CHECK_EQ(xfer_events(e, 4), 1); /* one event, from the Event Data TRB */
    check_ed_event(&e[0], RUN2_ED, VX_CC_SUCCESS, 8);
    CHECK_EQ(in_buf(0)[2], 4);
    CHECK_EQ(x.slot[0].ep[3].deq, d.in_tr + 32); /* past the whole TD */
    CHECK(!x.slot[0].ep[3].seen);
    CHECK_EQ(pg.c.reports_done, 1);
    CHECK_EQ(pg.c.xfer_errors, 0);
    CHECK_EQ(pg.tr.refused, 0);
}

TEST(in_td_queued_after_the_report_completes_at_once) {
    struct vxhci_trb e[4];

    configured();
    dev_configure();
    key_press(0x04, true);
    in_td_run2(8, 0);
    fdrv_db1(&d, 3);
    CHECK_EQ(xfer_events(e, 4), 1);
    check_ed_event(&e[0], RUN2_ED, VX_CC_SUCCESS, 8);
    CHECK_EQ(in_buf(0)[2], 4);
    key_press(0x04, false); /* and the next TD, queued before the report exists */
    in_td_run2(8, 0);
    fdrv_db1(&d, 3);
    CHECK_EQ(xfer_events(e, 4), 1);
    check_ed_event(&e[0], RUN2_ED, VX_CC_SUCCESS, 8);
    CHECK_EQ(in_buf(2)[2], 0);
    CHECK_EQ(x.slot[0].ep[3].deq, d.in_tr + 64);
    CHECK_EQ(pg.c.reports_done, 2);
}

TEST(in_td_short_report_event_data_is_short_packet_with_edtla) {
    struct vxhci_trb e[4];

    configured();
    dev_configure();
    in_td_run2(64, 0);
    fdrv_db1(&d, 3);
    key_press(0x04, true);
    vxhci_pump(&x, d.now_us += 10000);
    CHECK_EQ(xfer_events(e, 4), 1); /* the Normal TRB has neither IOC nor ISP: only the Event Data event */
    check_ed_event(&e[0], RUN2_ED, VX_CC_SHORT_PACKET, 8); /* EDTLA: the 8 bytes that moved */
    CHECK_EQ(in_buf(0)[2], 4);
    CHECK_EQ(x.slot[0].ep[3].deq, d.in_tr + 32);
}

TEST(in_td_normal_with_isp_gets_its_own_short_event_before_the_event_data) {
    struct vxhci_trb e[4];

    configured();
    dev_configure();
    key_press(0x04, true);
    in_td_run2(64, VX_TRB_ISP);
    fdrv_db1(&d, 3);
    CHECK_EQ(xfer_events(e, 4), 2);
    CHECK_EQ(VX_TRB_TYPE(e[0].ctrl), VX_TRB_EV_TRANSFER);
    CHECK(!(e[0].ctrl & VX_TRB_ED));
    CHECK_EQ(e[0].param, d.in_tr);
    CHECK_EQ(e[0].status >> 24, VX_CC_SHORT_PACKET);
    CHECK_EQ(e[0].status & 0xFFFFFF, 56);
    check_ed_event(&e[1], RUN2_ED, VX_CC_SHORT_PACKET, 8);
}

TEST(in_td_needing_two_events_waits_with_one_free_event_slot) {
    struct vxhci_trb e[4];
    u32 n;

    started_er = 16;
    configured();
    started_er = 256;
    dev_configure();
    fdrv_events(&d, ev, 64);
    for (u32 i = 0; i < 14; i++)
        fdrv_post(&d, VX_TRB_NOOP_CMD, 0, 0);
    fdrv_db0(&d); /* 14 unread events in a 16-entry ring: one slot free */
    in_td_run2(64, VX_TRB_ISP); /* a short report posts the Short Packet event and the Event Data event: two */
    key_press(0x04, true);
    CHECK_EQ(kbd.q_n, 1);
    fdrv_db1(&d, 3);
    CHECK(x.xfer_wait); /* not enough room for both events: nothing posted, the report stays in the keyboard */
    CHECK_EQ(kbd.q_n, 1);
    CHECK_EQ(x.slot[0].ep[3].deq, d.in_tr);
    CHECK_EQ(pg.c.reports_done, 0);
    n = fdrv_events(&d, ev, 64); /* the guest reads the 14: only those, no transfer event over them */
    CHECK_EQ(n, 14);
    CHECK_EQ(xfer_events(e, 4), 2); /* the ERDP write frees the ring and both events are delivered */
    CHECK_EQ(e[0].status >> 24, VX_CC_SHORT_PACKET);
    check_ed_event(&e[1], RUN2_ED, VX_CC_SHORT_PACKET, 8);
    CHECK_EQ(kbd.q_n, 0);
    CHECK_EQ(x.slot[0].ep[3].deq, d.in_tr + 32);
}

TEST(in_td_of_three_normals_then_event_data) {
    struct vxhci_trb e[4];
    static const u8 want[8] = {0, 0, 4, 0, 0, 0, 0, 0};
    u8 got[8];

    configured();
    dev_configure();
    fdrv_in_put(&d, 1, 2, VX_TRB_CH);
    fdrv_in_put(&d, 1, 3, VX_TRB_CH | VX_TRB_IOC); /* an IOC in the middle makes its own event */
    fdrv_in_put(&d, 1, 3, VX_TRB_CH);
    fdrv_in_raw(&d, VX_TRB_EVDATA, RUN2_ED, 0, VX_TRB_IOC);
    fdrv_db1(&d, 3);
    CHECK_EQ(xfer_events(e, 4), 0);
    key_press(0x04, true);
    vxhci_pump(&x, d.now_us += 10000);
    CHECK_EQ(xfer_events(e, 4), 2);
    CHECK(!(e[0].ctrl & VX_TRB_ED));
    CHECK_EQ(e[0].param, d.in_tr + 16);
    CHECK_EQ(e[0].status >> 24, VX_CC_SUCCESS);
    check_ed_event(&e[1], RUN2_ED, VX_CC_SUCCESS, 8);
    memcpy(got, in_buf(0), 2); /* the report is spread over the three buffers in order */
    memcpy(got + 2, in_buf(1), 3);
    memcpy(got + 5, in_buf(2), 3);
    CHECK_MEM(got, want, 8);
    CHECK_EQ(x.slot[0].ep[3].deq, d.in_tr + 64);
}

TEST(in_td_event_data_without_ioc_makes_no_event) {
    struct vxhci_trb e[4];

    configured();
    dev_configure();
    key_press(0x04, true);
    fdrv_in_put(&d, 1, 8, VX_TRB_CH);
    fdrv_in_raw(&d, VX_TRB_EVDATA, RUN2_ED, 0, 0);
    fdrv_db1(&d, 3);
    CHECK_EQ(xfer_events(e, 4), 0);
    CHECK_EQ(x.slot[0].ep[3].deq, d.in_tr + 32);
    CHECK_EQ(pg.c.reports_done, 1);
}

TEST(in_td_with_a_link_between_the_normal_and_the_event_data) {
    struct vxhci_trb e[4];

    configured();
    dev_configure();
    /* the ring is walked from the slot before the Link back: Normal (CH) there, the Link, the Event Data TRB at slot 0 */
    CHECK_EQ(slot_cmd(VX_TRB_STOP_EP, 0, 3u << 16), VX_CC_SUCCESS);
    CHECK_EQ(slot_cmd(VX_TRB_SET_TR_DEQ, d.in_tr + (FDRV_IN_TRB - 2) * 16 | 1, 3u << 16), VX_CC_SUCCESS);
    d.in_idx = FDRV_IN_TRB - 2;
    /* the slot after the Event Data TRB holds the previous pass's TRB (cycle 1): a ring is never all zeros after its first lap */
    *(struct vxhci_trb *)fdrv_ptr(&d, d.in_tr + 16) = (struct vxhci_trb){0, 8, VX_TRB_NORMAL << 10 | 1};
    key_press(0x04, true);
    fdrv_in_put(&d, 1, 8, VX_TRB_CH);
    fdrv_in_raw(&d, VX_TRB_EVDATA, RUN2_ED, 0, VX_TRB_IOC);
    fdrv_db1(&d, 3);
    CHECK_EQ(xfer_events(e, 4), 1);
    check_ed_event(&e[0], RUN2_ED, VX_CC_SUCCESS, 8);
    CHECK_EQ(x.slot[0].ep[3].deq, d.in_tr + 16); /* past the Event Data TRB at slot 0 */
    CHECK_EQ(x.slot[0].ep[3].dcs, 0);            /* the cycle toggled at the Link */
    CHECK_EQ(pg.c.xfer_errors, 0);
}

TEST(in_td_stop_endpoint_with_event_data_pending_then_set_dequeue) {
    struct vxhci_trb e[4];

    configured();
    dev_configure();
    in_td_run2(8, 0);
    fdrv_db1(&d, 3);
    CHECK(x.slot[0].ep[3].seen);
    fdrv_post(&d, VX_TRB_STOP_EP, 0, 1u << 24 | 3u << 16);
    fdrv_db0(&d);
    CHECK_EQ(xfer_events(e, 4), 2);
    CHECK_EQ(e[0].status >> 24, VX_CC_STOPPED);
    CHECK(!(e[0].ctrl & VX_TRB_ED));
    CHECK_EQ(e[0].param, d.in_tr); /* the Normal TRB at the start of the TD */
    CHECK_EQ(VX_TRB_TYPE(e[1].ctrl), VX_TRB_EV_CMD_DONE);
    CHECK_EQ(e[1].status >> 24, VX_CC_SUCCESS);
    CHECK_EQ(outp(32 * 3)[0] & 7, VX_EP_STOPPED);
    CHECK_EQ(x.slot[0].ep[3].deq, d.in_tr); /* the TD is still queued whole */
    CHECK_EQ(outp(32 * 3 + 8)[0], (u32)(d.in_tr | 1));
    key_press(0x04, true);
    vxhci_pump(&x, d.now_us += 10000); /* a stopped endpoint completes nothing */
    CHECK_EQ(xfer_events(e, 4), 0);
    CHECK_EQ(slot_cmd(VX_TRB_SET_TR_DEQ, d.in_tr | 1, 3u << 16), VX_CC_SUCCESS);
    fdrv_db1(&d, 3);
    CHECK_EQ(xfer_events(e, 4), 1);
    check_ed_event(&e[0], RUN2_ED, VX_CC_SUCCESS, 8);
    CHECK_EQ(x.slot[0].ep[3].deq, d.in_tr + 32);
}

TEST(in_td_walk_is_bounded) {
    struct vxhci_trb e[4];
    u32 cc = 0;

    configured();
    dev_configure();
    /* a TD that is still chained at its fourth TRB: TRB Error (the chain bound stays 4), the dequeue behind it */
    fdrv_in_put(&d, 3, 8, VX_TRB_CH);
    fdrv_in_raw(&d, VX_TRB_EVDATA, RUN2_ED, 0, VX_TRB_CH | VX_TRB_IOC);
    fdrv_db1(&d, 3);
    CHECK_EQ(one_xfer_event(&cc), 1);
    CHECK_EQ(cc, VX_CC_TRB_ERROR);
    CHECK_EQ(pg.tr.first.site, VXS_IN_TRB);
    CHECK_EQ(x.slot[0].ep[3].state, VX_EP_HALTED);
    /* a Link that points at itself: the walk ends with its read budget, no event, no hang */
    CHECK_EQ(slot_cmd(VX_TRB_RESET_EP, 0, 3u << 16), VX_CC_SUCCESS);
    CHECK_EQ(slot_cmd(VX_TRB_SET_TR_DEQ, d.in_tr + 0x800 | 1, 3u << 16), VX_CC_SUCCESS);
    *(struct vxhci_trb *)fdrv_ptr(&d, d.in_tr + 0x800) = (struct vxhci_trb){d.in_tr + 0x800, 0, VX_TRB_LINK << 10 | 1};
    fdrv_db1(&d, 3);
    CHECK_EQ(xfer_events(e, 4), 0);
    CHECK_EQ(x.slot[0].ep[3].state, VX_EP_RUNNING);
}

TEST(in_td_event_data_alone_completes_without_a_report) {
    struct vxhci_trb e[4];

    configured();
    dev_configure();
    fdrv_in_raw(&d, VX_TRB_EVDATA, RUN2_ED, 0, VX_TRB_IOC);
    fdrv_db1(&d, 3);
    CHECK_EQ(xfer_events(e, 4), 1);
    check_ed_event(&e[0], RUN2_ED, VX_CC_SUCCESS, 0);
    CHECK_EQ(x.slot[0].ep[3].deq, d.in_tr + 16);
    CHECK_EQ(pg.c.reports_done, 0);
}

TEST(in_td_no_op_transfer_trb_completes_without_a_report) {
    struct vxhci_trb e[4];

    configured();
    dev_configure();
    fdrv_in_raw(&d, VX_TRB_NOOP, 0, 0, VX_TRB_IOC);
    fdrv_db1(&d, 3);
    CHECK_EQ(xfer_events(e, 4), 1);
    CHECK(!(e[0].ctrl & VX_TRB_ED));
    CHECK_EQ(e[0].param, d.in_tr);
    CHECK_EQ(e[0].status >> 24, VX_CC_SUCCESS);
    CHECK_EQ(x.slot[0].ep[3].deq, d.in_tr + 16);
    CHECK_EQ(pg.c.xfer_errors, 0);
}

TEST(in_td_no_op_chained_to_a_normal_waits_for_the_report) {
    struct vxhci_trb e[4];

    configured();
    dev_configure();
    fdrv_in_raw(&d, VX_TRB_NOOP, 0, 0, VX_TRB_CH);
    fdrv_in_put(&d, 1, 8, VX_TRB_IOC);
    fdrv_db1(&d, 3);
    CHECK_EQ(xfer_events(e, 4), 0);
    CHECK_EQ(x.slot[0].ep[3].deq, d.in_tr);
    key_press(0x04, true);
    vxhci_pump(&x, d.now_us += 10000);
    CHECK_EQ(xfer_events(e, 4), 1);
    CHECK_EQ(e[0].param, d.in_tr + 32 - 16); /* the Normal TRB's own IOC event */
    CHECK_EQ(x.slot[0].ep[3].deq, d.in_tr + 32);
}

TEST(in_trb_types_that_cannot_be_on_an_interrupt_in_ring_stay_trb_errors) {
    static const u32 bad[] = {VX_TRB_SETUP, VX_TRB_DATA, VX_TRB_STATUS};

    for (u32 i = 0; i < sizeof bad / sizeof *bad; i++) {
        u32 cc = 0;

        configured();
        fdrv_in_raw(&d, bad[i], 0, 8, VX_TRB_IOC);
        fdrv_db1(&d, 3);
        CHECK_EQ(one_xfer_event(&cc), 1);
        CHECK_EQ(cc, VX_CC_TRB_ERROR);
        CHECK_EQ(pg.tr.first.site, VXS_IN_TRB);
    }
}

/* ---- the path from the inject ring to a Transfer Event and the SPI line (G2 run 2: taken 46 dropped 46) ---- */

static void inj_put(u64 idx, u8 code, u8 down)
{
    pg.inj[idx % VINPUT_INJ_SLOTS] = (struct vinput_inj){.seq = (u32)(idx + 1), .kind = VINPUT_INJ_KEY, .code = code, .down = down};
    __atomic_store_n(&pg.inj_head, idx + 1, __ATOMIC_RELEASE);
}

TEST(inject_ring_to_pending_in_td_to_event_and_spi_line) {
    static struct vinput_src src;
    struct vxhci_trb e[4];

    drv(256);
    d.win = true;
    CHECK(fdrv_enumerate(&d)); /* two Normal TRBs wait on DCI 3 */
    regw(VX_IMAN, VX_IMAN_IP | VX_IMAN_IE);
    CHECK(!vxhci_irq(&x));
    inj_put(0, 0x04, 1);
    CHECK_EQ(vinput_poll(&src, &pg, &kbd), 1);
    CHECK_EQ(pg.inj_taken, 1);
    CHECK_EQ(pg.inj_dropped, 0); /* the keyboard was configured: queued, not dropped */
    CHECK_EQ(pg.c.reports, 1);
    vxhci_pump(&x, d.now_us += 10000);
    CHECK(vxhci_irq(&x)); /* the SPI line is up */
    CHECK_EQ(fdrv_events(&d, e, 4), 1);
    CHECK_EQ(pg.c.reports_done, 1);
    CHECK(pg.ms_t[VX_MS_FIRST_REPORT] != 0);
    CHECK_EQ(in_buf(0)[2], 4);
}

/* keys with no TD waiting and no running endpoint are not dropped: the keyboard queues the reports for the next TD */
TEST(inject_without_a_pending_td_queues_and_delivers_later) {
    static struct vinput_src src;
    struct vxhci_trb e[4];

    configured();
    dev_configure();
    inj_put(0, 0x04, 1);
    inj_put(1, 0x04, 0);
    CHECK_EQ(vinput_poll(&src, &pg, &kbd), 2);
    CHECK_EQ(pg.inj_dropped, 0);
    vxhci_pump(&x, d.now_us += 10000);
    CHECK_EQ(pg.c.reports_done, 0);
    in_td_run2(8, 0);
    in_td_run2(8, 0);
    fdrv_db1(&d, 3);
    CHECK_EQ(xfer_events(e, 4), 2);
    CHECK_EQ(pg.c.reports_done, 2);
    CHECK_EQ(in_buf(0)[2], 4);
    CHECK_EQ(in_buf(2)[2], 0);
}

/* dropped means one thing: the keyboard was not configured when the key was taken (SET_CONFIGURATION never ran, or a bus reset
 * took it back); run 2's slot was disabled and the port reset after the refusal */
TEST(inject_before_configuration_is_dropped_and_counted) {
    static struct vinput_src src;

    started();
    CHECK(!vusb_configured(&dev));
    inj_put(0, 0x04, 1);
    CHECK_EQ(vinput_poll(&src, &pg, &kbd), 1);
    CHECK_EQ(pg.inj_taken, 1);
    CHECK_EQ(pg.inj_dropped, 1);
    CHECK_EQ(pg.c.reports, 0);
    CHECK_EQ(pg.c.dropped_unconfigured, 1);
}

/* a stall on a request with no data stage points at the Status TRB, also when an Event Data TRB is chained behind it */
TEST(xfer_no_data_stall_points_at_the_status_trb) {
    struct vusb_setup bad = {0x00, 0x7F, 0, 0, 0};
    u8 b[8];
    u32 len = 0;

    enabled_and_addressed();
    CHECK_EQ(fdrv_ctrl(&d, &bad, b, &len, 0), VX_CC_STALL);
    CHECK_EQ(d.ev[0].param, d.ep0_tr + 16); /* Setup, Status */
    CHECK_EQ(x.slot[0].ep[1].deq, d.ep0_tr + 32);
}

TEST(xfer_no_data_stall_with_event_data_behind_the_status_points_at_the_status_trb) {
    struct vusb_setup bad = {0x00, 0x7F, 0, 0, 0};
    u8 b[8];
    u32 len = 0;

    enabled_and_addressed();
    d.win = true;
    CHECK_EQ(fdrv_ctrl(&d, &bad, b, &len, 0), VX_CC_STALL);
    CHECK_EQ(d.ev[0].param, d.ep0_tr + 16); /* the Status TRB, not the Event Data TRB after it */
}

/* a device Stall is not a model refusal: it counts in `stalls`, not in the trace's refused/first, so a refusal after it is the first */
TEST(trace_stall_is_not_a_refusal) {
    struct vusb_setup bad = {0x80, 6, 0x0600, 0, 10};
    u8 b[16];
    u32 len = 0;

    enabled_and_addressed();
    CHECK_EQ(fdrv_ctrl(&d, &bad, b, &len, 0), VX_CC_STALL);
    CHECK_EQ(pg.c.stalls, 1);
    CHECK_EQ(pg.tr.refused, 0);
    CHECK_EQ(pg.tr.first.kind, 0);
    CHECK_EQ(pg.tr.r[(pg.tr.n - 2) % VINPUT_TRACE_SLOTS].site, VXS_TD_STALL); /* still in the ring */
    CHECK_EQ(slot_cmd(VX_TRB_ADDRESS_DEV, d.in_ctx, 0), VX_CC_CONTEXT_STATE);
    CHECK_EQ(pg.tr.refused, 1);
    CHECK_EQ(pg.tr.first.site, VXS_CMD_ADDR_STATE);
}

/* ---- the SMP rule: the trap side (a guest driver's register writes) against the pump side (a vCPU tick) ---- */

#define CONC_TAPS 2000
#define CONC_MAX_REPORTS 4200

static u32 conc_lock;
static volatile u32 conc_done;
static u8 conc_rep[CONC_MAX_REPORTS][8];
static u32 conc_n, conc_out, conc_bad_events;
static u64 conc_now;

/* One guest driver poll: events read without the lock (the cycle dword first, with acquire), buffers read without the lock,
 * ERDP written inside it. Returns the events taken. */
static u32 conc_take(void)
{
    struct vxhci_trb *r = (struct vxhci_trb *)fdrv_ptr(&d, d.er);
    u32 n = 0;

    for (;;) {
        struct vxhci_trb t = r[d.er_idx];
        u32 type, cc;

        t.ctrl = __atomic_load_n(&r[d.er_idx].ctrl, __ATOMIC_ACQUIRE);
        if ((t.ctrl & 1) != d.er_cyc)
            break;
        t.param = r[d.er_idx].param;
        t.status = r[d.er_idx].status;
        type = VX_TRB_TYPE(t.ctrl);
        cc = t.status >> 24;
        if (type != 32 && type != 33 && type != 34)
            conc_bad_events++;
        if (type == VX_TRB_EV_TRANSFER) {
            u64 buf;

            if (cc != VX_CC_SUCCESS || (t.status & 0xFFFFFF) != 0 || t.param < d.in_tr || t.param >= d.in_tr + FDRV_IN_TRB * 16 || (t.param & 15))
                conc_bad_events++;
            else if (conc_n < CONC_MAX_REPORTS) {
                buf = ((struct vxhci_trb *)fdrv_ptr(&d, t.param))->param;
                memcpy(conc_rep[conc_n++], fdrv_ptr(&d, buf), 8);
                conc_out--;
            }
        }
        if (++d.er_idx == d.er_trbs) {
            d.er_idx = 0;
            d.er_cyc ^= 1;
        }
        n++;
    }
    if (n) {
        vx_lock(&conc_lock);
        vxhci_write(&x, VX_ERDP, 8, (d.er + (u64)d.er_idx * 16) | VX_ERDP_EHB, conc_now += 1000);
        vx_unlock(&conc_lock);
    }
    return n;
}

static void conc_post(void)
{
    if (conc_out >= 2)
        return;
    fdrv_in_put(&d, 2 - conc_out, 8, VX_TRB_IOC | VX_TRB_ISP);
    conc_out = 2;
    vx_lock(&conc_lock);
    vxhci_write(&x, VX_DB1, 4, 3, conc_now += 1000);
    vx_unlock(&conc_lock);
}

static void *conc_trap(void *arg)
{
    while (!__atomic_load_n(&conc_done, __ATOMIC_ACQUIRE)) {
        conc_take();
        conc_post();
        sched_yield();
    }
    return NULL;
}

static void *conc_pump(void *arg)
{
    for (u32 i = 0; i < CONC_TAPS; i++) {
        struct vkbd_event down = {(u8)(0x04 + i % 26), 1}, up = {(u8)(0x04 + i % 26), 0};

        while (!vx_trylock(&conc_lock)) {
            __atomic_fetch_add(&pg.c.pump_busy, 1, __ATOMIC_RELAXED);
            sched_yield();
        }
        vkbd_apply(&kbd, &down, 1);
        vkbd_apply(&kbd, &up, 1);
        vxhci_pump(&x, 5000000 + (u64)i * 10000);
        vx_unlock(&conc_lock);
        if (i % 8 == 0)
            sched_yield();
    }
    __atomic_store_n(&conc_done, 1, __ATOMIC_RELEASE);
    return NULL;
}

TEST(vx_lock_trap_and_pump_concurrent) {
    pthread_t t, p;
    u32 pos = 0;

    drv(256);
    CHECK(fdrv_enumerate(&d));
    conc_n = conc_bad_events = 0;
    conc_out = 2; /* fdrv_enumerate posted two */
    conc_done = 0;
    conc_lock = 0;
    conc_now = d.now_us;
    CHECK_EQ(pthread_create(&t, NULL, conc_trap, NULL), 0);
    CHECK_EQ(pthread_create(&p, NULL, conc_pump, NULL), 0);
    pthread_join(p, NULL);
    pthread_join(t, NULL);
    for (u32 i = 0; i < 100 && (i == 0 || kbd.q_n); i++) { /* the final drain, one thread */
        conc_take();
        conc_post();
        vxhci_pump(&x, 9000000 + (u64)i * 10000);
    }
    conc_take();
    CHECK_EQ(kbd.q_n, 0);
    CHECK_EQ(conc_bad_events, 0);
    CHECK_EQ(d.bad_n, 0);
    CHECK(!(reg(VX_USBSTS) & VX_STS_HCE));
    CHECK_EQ(pg.c.reports_done, pg.c.reports - pg.c.coalesced);
    CHECK_EQ(conc_n, pg.c.reports_done);
    CHECK(conc_n > 0);
    for (u32 i = 0; i < 8; i++)
        CHECK_EQ(conc_rep[conc_n - 1][i], 0);
    for (u32 r = 0; r < conc_n; r++) { /* the pressed usages, in delivery order, are a subsequence of the injected order */
        u8 u = conc_rep[r][2];

        if (!u)
            continue;
        while (pos < CONC_TAPS && 0x04 + pos % 26 != u)
            pos++;
        CHECK(pos < CONC_TAPS);
        pos++;
    }
}
