// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* The virtual USB device: descriptor bytes, standard and HID class requests, the IN endpoint. */
#include <string.h>
#include "dbg_test.h"
#include "vkbd.h"
#include "vusb_dev.h"

static struct vinput_page pg;
static struct vkbd kbd;
static struct vusb_dev dev;
static u8 buf[512];
static u32 n;

static const struct vusb_iface kbd_row = {1, 1, 1, 10, 8, vusb_kbd_report_desc, 65, &vkbd_ops, &kbd};

static void fresh(void)
{
    memset(&pg, 0, sizeof pg);
    vkbd_init(&kbd, &pg);
    CHECK(vusb_init(&dev, &kbd_row, 1, VUSB_PID_B2, &pg));
}

static enum vusb_ctl ctl(u8 rt, u8 req, u16 val, u16 idx, u16 len, const u8 *data, u32 dlen)
{
    struct vusb_setup s = {rt, req, val, idx, len};

    if (data)
        memcpy(buf, data, dlen);
    n = dlen;
    return vusb_control(&dev, &s, buf, &n, 1000);
}

static void configure(void)
{
    CHECK_EQ(ctl(0x00, 9, 1, 0, 0, NULL, 0), VUSB_CTL_OK);
}

TEST(vusb_device_descriptor_bytes) {
    static const u8 want[18] = {0x12, 0x01, 0x00, 0x02, 0x00, 0x00, 0x00, 0x40, 0x09, 0x12, 0x20, 0x0B, 0x00, 0x01, 0x01, 0x02, 0x00, 0x01};

    fresh();
    CHECK_EQ(ctl(0x80, 6, 0x0100, 0, 64, NULL, 0), VUSB_CTL_OK);
    CHECK_EQ(n, 18);
    CHECK(!memcmp(buf, want, 18));
    CHECK(pg.ms_t[VX_MS_DEV_DESC] != 0);
}

TEST(vusb_config_descriptor_bytes) {
    static const u8 want[34] = {0x09, 0x02, 0x22, 0x00, 0x01, 0x01, 0x00, 0x80, 0x32, 0x09, 0x04, 0x00, 0x00, 0x01, 0x03, 0x01, 0x01, 0x00,
                                0x09, 0x21, 0x11, 0x01, 0x00, 0x01, 0x22, 0x41, 0x00, 0x07, 0x05, 0x81, 0x03, 0x08, 0x00, 0x0A};

    fresh();
    CHECK_EQ(ctl(0x80, 6, 0x0200, 0, 255, NULL, 0), VUSB_CTL_OK);
    CHECK_EQ(n, 34);
    CHECK(!memcmp(buf, want, 34));
}

TEST(vusb_report_descriptor_bytes) {
    static const u8 want[65] = {0x05, 0x01, 0x09, 0x06, 0xA1, 0x01, 0x05, 0x07, 0x19, 0xE0, 0x29, 0xE7, 0x15, 0x00, 0x25, 0x01, 0x75,
                                0x01, 0x95, 0x08, 0x81, 0x02, 0x95, 0x01, 0x75, 0x08, 0x81, 0x01, 0x95, 0x05, 0x75, 0x01, 0x05, 0x08,
                                0x19, 0x01, 0x29, 0x05, 0x91, 0x02, 0x95, 0x01, 0x75, 0x03, 0x91, 0x01, 0x95, 0x06, 0x75, 0x08, 0x15,
                                0x00, 0x26, 0xFF, 0x00, 0x05, 0x07, 0x19, 0x00, 0x2A, 0xFF, 0x00, 0x81, 0x00, 0xC0};

    fresh();
    CHECK_EQ(ctl(0x81, 6, 0x2200, 0, 255, NULL, 0), VUSB_CTL_OK);
    CHECK_EQ(n, 65);
    CHECK(!memcmp(buf, want, 65));
    CHECK(pg.ms_t[VX_MS_REPORT_DESC] != 0);
}

TEST(vusb_hid_descriptor_bytes) {
    static const u8 want[9] = {0x09, 0x21, 0x11, 0x01, 0x00, 0x01, 0x22, 0x41, 0x00};

    fresh();
    CHECK_EQ(ctl(0x81, 6, 0x2100, 0, 255, NULL, 0), VUSB_CTL_OK);
    CHECK_EQ(n, 9);
    CHECK(!memcmp(buf, want, 9));
}

TEST(vusb_strings) {
    fresh();
    CHECK_EQ(ctl(0x80, 6, 0x0300, 0, 255, NULL, 0), VUSB_CTL_OK);
    CHECK_EQ(n, 4);
    CHECK(!memcmp(buf, "\x04\x03\x09\x04", 4));
    CHECK_EQ(ctl(0x80, 6, 0x0301, 0x0409, 255, NULL, 0), VUSB_CTL_OK);
    CHECK_EQ(n, 18);
    CHECK(!memcmp(buf, "\x12\x03\x4F\x00", 4));
    CHECK_EQ(ctl(0x80, 6, 0x0302, 0x0409, 255, NULL, 0), VUSB_CTL_OK);
    CHECK_EQ(n, 36);
    CHECK_EQ(buf[0], 0x24);
    CHECK_EQ(ctl(0x80, 6, 0x0303, 0x0409, 255, NULL, 0), VUSB_CTL_STALL);
    CHECK_EQ(ctl(0x80, 6, 0x0301, 0x0409, 2, NULL, 0), VUSB_CTL_OK);
    CHECK_EQ(n, 2);
}

TEST(vusb_get_descriptor_truncates) {
    fresh();
    CHECK_EQ(ctl(0x80, 6, 0x0200, 0, 9, NULL, 0), VUSB_CTL_OK);
    CHECK_EQ(n, 9);
    CHECK_EQ(buf[2], 0x22);
    CHECK_EQ(buf[3], 0x00);
}

TEST(vusb_qualifier_and_bos_stall) {
    fresh();
    CHECK_EQ(ctl(0x80, 6, 0x0600, 0, 10, NULL, 0), VUSB_CTL_STALL);
    CHECK_EQ(ctl(0x80, 6, 0x0700, 0, 255, NULL, 0), VUSB_CTL_STALL);
    CHECK_EQ(ctl(0x80, 6, 0x0F00, 0, 5, NULL, 0), VUSB_CTL_STALL);
}

TEST(vusb_four_interface_table_extends_without_reshaping) {
    static struct vusb_dev one, four;
    struct vusb_iface rows[4];
    u32 i;

    fresh();
    rows[0] = kbd_row;
    rows[1] = (struct vusb_iface){1, 2, 2, 10, 8, vusb_kbd_report_desc, 65, &vkbd_ops, &kbd};
    rows[2] = (struct vusb_iface){0, 0, 3, 10, 8, vusb_kbd_report_desc, 65, &vkbd_ops, &kbd};
    rows[3] = (struct vusb_iface){0, 0, 4, 10, 8, vusb_kbd_report_desc, 65, &vkbd_ops, &kbd};
    one = dev;
    CHECK(vusb_init(&four, rows, 4, VUSB_PID_B2, &pg));
    CHECK_EQ(four.cfg[4], 4);
    CHECK_EQ(four.cfg[2] | four.cfg[3] << 8, 109);
    CHECK_EQ(four.cfg_len, 109);
    for (i = 0; i < 4; i++) {
        CHECK_EQ(four.cfg[9 + 25 * i + 2], i);
        CHECK_EQ(four.cfg[9 + 25 * i + 20], 0x81 + i);
    }
    CHECK(!memcmp(four.cfg + 9, one.cfg + 9, 25));
}

TEST(vusb_init_refuses_bad_tables) {
    struct vusb_iface rows[5];
    u32 i;

    fresh();
    for (i = 0; i < 5; i++) {
        rows[i] = kbd_row;
        rows[i].ep_in = 1 + i;
    }
    CHECK(!vusb_init(&dev, rows, 0, VUSB_PID_B2, &pg));
    CHECK(!vusb_init(&dev, rows, 5, VUSB_PID_B2, &pg));
    CHECK(vusb_init(&dev, rows, 4, VUSB_PID_B2, &pg));
    rows[1].ep_in = 1;
    CHECK(!vusb_init(&dev, rows, 2, VUSB_PID_B2, &pg));
    rows[1].ep_in = 0;
    CHECK(!vusb_init(&dev, rows, 2, VUSB_PID_B2, &pg));
    rows[1].ep_in = 16;
    CHECK(!vusb_init(&dev, rows, 2, VUSB_PID_B2, &pg));
}

TEST(vusb_set_configuration) {
    fresh();
    CHECK(!vusb_configured(&dev));
    CHECK_EQ(ctl(0x00, 9, 1, 0, 0, NULL, 0), VUSB_CTL_OK);
    CHECK(vusb_configured(&dev));
    CHECK_EQ(ctl(0x80, 8, 0, 0, 1, NULL, 0), VUSB_CTL_OK);
    CHECK_EQ(n, 1);
    CHECK_EQ(buf[0], 1);
    CHECK(kbd.configured);
    CHECK(pg.ms_t[VX_MS_CONFIGURED] != 0);
    CHECK_EQ(pg.c.config, 1);
    CHECK_EQ(ctl(0x00, 9, 2, 0, 0, NULL, 0), VUSB_CTL_STALL);
    CHECK_EQ(ctl(0x00, 9, 0, 0, 0, NULL, 0), VUSB_CTL_OK);
    CHECK(!vusb_configured(&dev));
    CHECK(!kbd.configured);
}

TEST(vusb_hid_idle_protocol) {
    fresh();
    CHECK_EQ(ctl(0x21, 10, 0x0000, 0, 0, NULL, 0), VUSB_CTL_OK);
    CHECK_EQ(ctl(0xA1, 2, 0, 0, 1, NULL, 0), VUSB_CTL_OK);
    CHECK_EQ(n, 1);
    CHECK_EQ(buf[0], 0);
    CHECK_EQ(ctl(0x21, 10, 0x0500, 0, 0, NULL, 0), VUSB_CTL_OK);
    CHECK_EQ(kbd.idle, 5);
    CHECK_EQ(pg.c.idle, 5);
    CHECK_EQ(ctl(0xA1, 2, 0, 0, 1, NULL, 0), VUSB_CTL_OK);
    CHECK_EQ(buf[0], 5);
    CHECK_EQ(ctl(0x21, 11, 0, 0, 0, NULL, 0), VUSB_CTL_OK);
    CHECK_EQ(ctl(0xA1, 3, 0, 0, 1, NULL, 0), VUSB_CTL_OK);
    CHECK_EQ(buf[0], 0);
    CHECK_EQ(kbd.protocol, 0);
    CHECK_EQ(pg.c.protocol, 0);
    vusb_bus_reset(&dev);
    CHECK_EQ(ctl(0xA1, 3, 0, 0, 1, NULL, 0), VUSB_CTL_OK);
    CHECK_EQ(buf[0], 1);
    CHECK_EQ(ctl(0x21, 11, 2, 0, 0, NULL, 0), VUSB_CTL_STALL);
}

TEST(vusb_set_report_output_leds) {
    static const u8 leds = 2;

    fresh();
    CHECK_EQ(ctl(0x21, 9, 0x0200, 0, 1, &leds, 1), VUSB_CTL_OK);
    CHECK_EQ(kbd.leds, 2);
    CHECK_EQ(ctl(0x21, 9, 0x0300, 0, 1, &leds, 1), VUSB_CTL_STALL);
}

TEST(vusb_get_report_input) {
    static const u8 want[8] = {0, 0, 4, 0, 0, 0, 0, 0};
    struct vkbd_event ev = {0x04, 1};

    fresh();
    configure();
    vkbd_apply(&kbd, &ev, 1);
    CHECK_EQ(ctl(0xA1, 1, 0x0100, 0, 8, NULL, 0), VUSB_CTL_OK);
    CHECK_EQ(n, 8);
    CHECK(!memcmp(buf, want, 8));
}

TEST(vusb_in_only_when_configured) {
    static const u8 want[8] = {0, 0, 4, 0, 0, 0, 0, 0};
    struct vkbd_event ev = {0x04, 1};
    u8 rep[8];

    fresh();
    vkbd_apply(&kbd, &ev, 1);
    CHECK(!vusb_in(&dev, 1, rep, 8, &n, 2000));
    configure();
    vkbd_apply(&kbd, &ev, 1);
    CHECK(vusb_in(&dev, 1, rep, 8, &n, 2000));
    CHECK_EQ(n, 8);
    CHECK(!memcmp(rep, want, 8));
    CHECK(!vusb_in(&dev, 2, rep, 8, &n, 2000));
    CHECK(vusb_ep_in_valid(&dev, 1));
    CHECK(!vusb_ep_in_valid(&dev, 2));
}

TEST(vusb_unknown_requests_stall) {
    fresh();
    CHECK_EQ(ctl(0xC0, 0x01, 0, 0, 8, NULL, 0), VUSB_CTL_STALL);
    CHECK_EQ(ctl(0x00, 5, 3, 0, 0, NULL, 0), VUSB_CTL_STALL);
    CHECK_EQ(ctl(0x81, 6, 0x2200, 1, 255, NULL, 0), VUSB_CTL_STALL);
    CHECK_EQ(ctl(0x82, 0, 0, 0x82, 2, NULL, 0), VUSB_CTL_STALL);
}
