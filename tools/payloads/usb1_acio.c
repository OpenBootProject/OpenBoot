// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include "result.h"

#define MMIO(pa) (0xe000000000ULL + (pa))
#define TOP MMIO(0x2ab000000ULL)
#define MXWRAP MMIO(0x2ab140000ULL)
#define CPU MMIO(0x2ab148000ULL)
#define CFG MMIO(0x2ab200000ULL)

static u64 ticks(void)
{
    u64 value;
    asm volatile("mrs %0, cntvct_el0" : "=r"(value));
    return value;
}

static u64 frequency(void)
{
    u64 value;
    asm volatile("mrs %0, cntfrq_el0" : "=r"(value));
    return value;
}

static void udelay(u32 microseconds)
{
    u64 deadline = ticks() + (u64)microseconds * frequency() / 1000000;
    while ((long)(ticks() - deadline) < 0)
        ;
}

static void rmw(u64 address, u32 clear, u32 set)
{
    payload_write32(address, (payload_read32(address) & ~clear) | set);
}

static int wait_mask(u64 address, u32 mask, u32 expected, u32 microseconds)
{
    u64 deadline = ticks() + (u64)microseconds * frequency() / 1000000;
    do {
        if ((payload_read32(address) & mask) == expected)
            return 0;
    } while ((long)(ticks() - deadline) < 0);
    return -1;
}

static u32 get32(const u8 *p)
{
    return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24);
}

static int string_equal(const u8 *a, const char *b, u32 limit)
{
    for (u32 i = 0; i < limit; i++) {
        if (a[i] != (u8)b[i])
            return 0;
        if (!b[i])
            return 1;
    }
    return 0;
}

static u64 find_node(const u8 *adt, u64 offset, const char *target, u32 depth,
                     u32 *budget, u64 *next)
{
    if (depth >= 32 || !*budget || !--*budget)
        return 0;
    u64 start = offset;
    u32 properties = get32(adt + offset);
    u32 children = get32(adt + offset + 4);
    if (properties > 512 || children > 512)
        return 0;
    offset += 8;
    int match = 0;
    for (u32 i = 0; i < properties; i++) {
        u32 size = get32(adt + offset + 32) & 0x7fffffff;
        if (size > 0x100000)
            return 0;
        if (string_equal(adt + offset, "name", 32))
            match = string_equal(adt + offset + 36, target, 32);
        offset += 36 + ((size + 3) & ~3U);
    }
    if (match) {
        *next = offset;
        return start;
    }
    for (u32 i = 0; i < children; i++) {
        u64 found = find_node(adt, offset, target, depth + 1, budget, next);
        if (found)
            return found;
        offset = *next;
    }
    *next = offset;
    return 0;
}

static u64 find_atc_phy1(const u8 *adt)
{
    u32 budget = 2048;
    u64 next = 0;
    return find_node(adt, 0, "atc-phy1", 0, &budget, &next);
}

static const u8 *get_property(const u8 *adt, u64 node, const char *name, u32 *length)
{
    u32 properties = get32(adt + node);
    node += 8;
    for (u32 i = 0; i < properties; i++) {
        u32 size = get32(adt + node + 32) & 0x7fffffff;
        if (string_equal(adt + node, name, 32)) {
            *length = size;
            return adt + node + 36;
        }
        node += 36 + ((size + 3) & ~3U);
    }
    *length = 0;
    return 0;
}

static u64 row_address(u32 row, u32 *length)
{
    switch (row) {
        case 0: *length = 0x4000; return MMIO(0x2aaa90000ULL);
        case 1: *length = 0x4000; return MMIO(0x2aa800000ULL);
        case 4: *length = 0x4000; return MMIO(0x2ab000800ULL);
        case 5: *length = 0x4000; return MMIO(0x2ab000a00ULL);
        case 8: *length = 0x4000; return MMIO(0x2ab003200ULL);
        case 9: *length = 0x4000; return MMIO(0x2ab003800ULL);
        case 10: *length = 0x4000; return MMIO(0x2ab003a00ULL);
        case 18: *length = 0x4000; return MMIO(0x2ab00b000ULL);
        case 20: *length = 0x4000; return MMIO(0x2ab00d000ULL);
        case 21: *length = 0x4000; return MMIO(0x2ab00e000ULL);
        case 27: *length = 0x4000; return MMIO(0x2ab01b000ULL);
        case 29: *length = 0x4000; return MMIO(0x2ab01d000ULL);
        case 30: *length = 0x4000; return MMIO(0x2ab01e000ULL);
        case 33: *length = 0x4000; return MMIO(0x2ab028000ULL);
        case 40: *length = 0x4000; return MMIO(0x2ab244000ULL);
        case 41: *length = 0x8000; return MMIO(0x2a8000000ULL);
        case 42: *length = 0x4000; return MMIO(0x2a8020000ULL);
        case 43: *length = 0x4000; return MMIO(0x2ab250000ULL);
        default: *length = 0; return 0;
    }
}

static u32 apply_tunables(const u8 *adt, u64 node, u32 row, const char *name, u32 *invalid)
{
    u32 length, row_length;
    const u8 *data = get_property(adt, node, name, &length);
    u64 base = row_address(row, &row_length);
    if (!data || !base)
        return 0;
    u32 writes = 0;
    for (u32 at = 0; at + 12 <= length; at += 12) {
        u32 offset = get32(data + at) & 0x07ffffff;
        u32 clear = get32(data + at + 4);
        u32 set = get32(data + at + 8);
        if (offset + 4 > row_length) {
            (*invalid)++;
            continue;
        }
        u32 old = payload_read32(base + offset);
        u32 value = (old & ~clear) | set;
        if (old != value) {
            payload_write32(base + offset, value);
            writes++;
        }
    }
    if (length % 12)
        (*invalid)++;
    return writes;
}

#define USB2_BASE MMIO(0x2aaa90000ULL)
#define USB2_EVENT_BASE MMIO(0x2aa800000ULL)

static u32 usb2_utmi_count;

static void usb2_host_init(const u8 *devtree, u64 node, u32 *invalid, u32 *writes)
{
    *writes += apply_tunables(devtree, node, 0, "tunable_USB2PHY_DFLT", invalid);
    *writes += apply_tunables(devtree, node, 0, "tunable_USB2PHY_HOST", invalid);
    udelay(10000);
    rmw(USB2_BASE + 0x04, 8, 0);
    udelay(10);
    rmw(USB2_BASE + 0x04, 1, 0);
    rmw(USB2_BASE + 0x04, 2, 0);
    rmw(USB2_EVENT_BASE + 0x00, 0, 9);
    rmw(USB2_BASE + 0x04, 0, 4);
    rmw(USB2_BASE + 0x1c, (1U << 29) | (1U << 30), 0);
    udelay(30);
    usb2_utmi_count = payload_read32(USB2_EVENT_BASE + 0x20);
    udelay(5000);
    rmw(USB2_BASE + 0x00, 7, 2);
}

static int powerup(void)
{
    rmw(CFG + 0x00, 0, 1);
    int small = wait_mask(CFG + 0x04, 1, 1, 1000);
    udelay(1);
    rmw(CFG + 0x00, 0, 2);
    int big = wait_mask(CFG + 0x04, 2, 2, 1000);
    udelay(1);
    rmw(CFG + 0x00, 4, 0);
    udelay(1);
    rmw(CFG + 0x2c, 1, 0);
    int ahb = wait_mask(CFG + 0x04, 1U << 8, 0, 1000);
    udelay(1);
    rmw(CFG + 0x00, 0, 8);
    return small ? -1 : big ? -2 : ahb ? -3 : 0;
}

static void txrx_remove_override(u32 lane)
{
    u32 without_lane = ~(1U << lane);
    u32 pair2 = (without_lane << 2) | 0xfffffff3;
    u32 pair6 = (without_lane << 6) | 0xffffff3f;
    payload_write32(TOP + 0x10, payload_read32(TOP + 0x10) & pair2);
    udelay(1);
    payload_write32(TOP + 0x10, payload_read32(TOP + 0x10) & pair6);
    udelay(1);
    payload_write32(TOP + 0x0c, payload_read32(TOP + 0x0c) &
                                   ((without_lane << 16) | 0xfffcffff));
    udelay(1);
    payload_write32(TOP + 0x0c, payload_read32(TOP + 0x0c) &
                                   ((without_lane << 8) | 0xfffffcff));
    udelay(1);
    payload_write32(TOP + 0x0c, payload_read32(TOP + 0x0c) &
                                   ((without_lane << 12) | 0xffffcfff));
    udelay(1);
    payload_write32(TOP + 0x120, payload_read32(TOP + 0x120) & pair6);
    udelay(1);
    payload_write32(TOP + 0x120, payload_read32(TOP + 0x120) & pair2);
    udelay(1);
    payload_write32(TOP + 0x120, payload_read32(TOP + 0x120) &
                                    ((without_lane << 10) | 0xfffff3ff));
    udelay(1);
}

#define DRD_BASE MMIO(0x2aa280000ULL)
#define PIPE_BASE MMIO(0x2aaa84000ULL)
#define POWER_BASE MMIO(0x2aaa80000ULL)
#define CONFIG_BASE MMIO(0x2aa200000ULL)
#define GLOBAL(off) (DRD_BASE + (off))

#define BIST_BASE MMIO(0x2ab029000ULL)

static int pipe_bist_override(int enable)
{
    if (!enable) {
        rmw(BIST_BASE + 0x110, 0x660, 0);
        rmw(BIST_BASE + 0x04, 0, 8);
        rmw(BIST_BASE + 0x04, 8, 0);
        rmw(BIST_BASE + 0x04, 1, 0);
        return 0;
    }
    rmw(BIST_BASE + 0x04, 0, 1);
    rmw(BIST_BASE + 0x10c, 0x1e000000, 0x04100000);
    rmw(BIST_BASE + 0x110, 0x660, 0x220);
    rmw(BIST_BASE + 0x04, 0, 8);
    rmw(BIST_BASE + 0x04, 8, 0);
    if (wait_mask(BIST_BASE + 0x104, 1U << 8, 0, 20000))
        return -80;
    rmw(BIST_BASE + 0x08, 0, 0x20);
    rmw(BIST_BASE + 0x08, 0x20, 0);
    rmw(BIST_BASE + 0x10c, 0x1e000000, 0x06000000);
    rmw(BIST_BASE + 0x110, 0x600, 0x200);
    rmw(BIST_BASE + 0x04, 0, 8);
    rmw(BIST_BASE + 0x04, 8, 0);
    if (wait_mask(BIST_BASE + 0x104, 1U << 6, 1U << 6, 130000))
        return -81;
    if (wait_mask(BIST_BASE + 0x104, 1U << 8, 0, 1000))
        return -82;
    rmw(BIST_BASE + 0x08, 0, 0x20);
    rmw(BIST_BASE + 0x08, 0x20, 0);
    return 0;
}

static int native_mode2(void)
{
    if ((payload_read32(PIPE_BASE + 0x0c) & 0x73) == 0x10)
        return 0;
    if (payload_read32(PIPE_BASE + 0x14) & 1)
        return -74;
    rmw(PIPE_BASE + 0x04, 0x0e, 0);
    rmw(PIPE_BASE + 0x00, 0, 1);
    int status = pipe_bist_override(1);
    if (status) {
        pipe_bist_override(0);
        return status;
    }
    rmw(PIPE_BASE + 0x20, 0x100f, 3);
    if (wait_mask(PIPE_BASE + 0x20, 0x100f, 3, 1000)) {
        pipe_bist_override(0);
        return -75;
    }
    pipe_bist_override(0);
    rmw(PIPE_BASE + 0x0c, 0x70, 0);
    udelay(5);
    rmw(PIPE_BASE + 0x0c, 3, 0);
    rmw(PIPE_BASE + 0x0c, 0x70, 0x10);
    rmw(PIPE_BASE + 0x00, 1, 0);
    rmw(PIPE_BASE + 0x00, 4, 0);
    return 0;
}

static int power_d0(void)
{
    rmw(PIPE_BASE + 0x1c, 1U << 4, 1U << 0);
    rmw(POWER_BASE + 0x10, 0xf, 0);
    rmw(POWER_BASE + 0x00, 0x30, 0);
    asm volatile("dsb sy" ::: "memory");
    rmw(PIPE_BASE + 0x1c, 0, 1U << 0);
    int status = wait_mask(POWER_BASE + 0x08, 1, 1, 200000);
    rmw(POWER_BASE + 0x14, 0xf, 0xd);
    if ((payload_read32(PIPE_BASE + 0x0c) & 3) != 2 &&
        wait_mask(CONFIG_BASE + 0x28, 1U << 30, 1U << 30, 100000))
        return -61;
    return status;
}

static u32 portsc(u32 offset)
{
    u32 caplength = payload_read32(DRD_BASE) & 0xff;
    return payload_read32(DRD_BASE + caplength + offset);
}

struct acio_rtkit {
    u32 eps;
    u32 hello;
    u32 started;
    u32 iop_power;
    u32 ap_sent;
    u32 booted;
    u32 messages;
    u32 unhandled;
    u64 last_message;
    u32 last_endpoint;
};

static int acio_send(u32 endpoint, u64 message)
{
    u64 deadline = ticks() + frequency() / 10;
    while (payload_read32(CPU + 0x110) & (1U << 16)) {
        if ((long)(ticks() - deadline) >= 0)
            return -1;
    }
    asm volatile("dsb sy" ::: "memory");
    payload_write64(CPU + 0x800, message);
    payload_write64(CPU + 0x808, endpoint);
    return 0;
}

static int acio_management(struct acio_rtkit *state, u64 message)
{
    u32 type = (message >> 52) & 0xff;
    if (type == 1) {
        u64 min = message & 0xffff;
        u64 max = (message >> 16) & 0xffff;
        if (min > 12 || max < 11)
            return -1;
        if (max > 12)
            max = 12;
        state->hello = 1;
        return acio_send(0, (2ULL << 52) | (max << 16) | max);
    }
    if (type == 8) {
        u32 base = (message >> 32) & 7;
        int done = (message >> 51) & 1;
        if (!base)
            state->eps |= (u32)message;
        u64 reply = (8ULL << 52) | ((u64)base << 32) | (done ? (1ULL << 51) : 1ULL);
        if (acio_send(0, reply))
            return -1;
        if (done && !state->started) {
            static const u8 order[5] = {3, 1, 2, 4, 8};
            for (u32 i = 0; i < sizeof(order); i++) {
                if (state->eps & (1U << order[i])) {
                    if (acio_send(0, (5ULL << 52) | ((u64)order[i] << 32) | 2))
                        return -1;
                }
            }
            state->started = 1;
        }
        return 0;
    }
    if (type == 7) {
        state->iop_power = message & 0xffff;
        if (state->iop_power == 0x20 && !state->ap_sent) {
            state->ap_sent = 1;
            return acio_send(0, (0xbULL << 52) | 0x20);
        }
        return 0;
    }
    if (type == 0xb) {
        state->booted = 1;
        return 0;
    }
    state->unhandled++;
    return 0;
}

static int acio_receive(struct acio_rtkit *state)
{
    if (payload_read32(CPU + 0x114) & (1U << 17))
        return 1;
    u64 message = payload_read64(CPU + 0x830);
    u32 endpoint = payload_read64(CPU + 0x838) & 0xff;
    asm volatile("dsb sy" ::: "memory");
    state->last_message = message;
    state->last_endpoint = endpoint;
    state->messages++;
    if (endpoint)
        state->unhandled++;
    else if (acio_management(state, message))
        return -1;
    return 0;
}

u64 acio_payload_main(struct payload_result *result, u8 *workspace, u8 *devtree, u64 arg)
{
    (void)workspace;
    result->magic = PAYLOAD_MAGIC;
    payload_stage(result, 1);
    int status = powerup();
    if (status) {
        result->values[12] = (u32)status;
        payload_stage(result, 0x10);
        return 0x10;
    }
    payload_stage(result, 2);

    u64 node = find_atc_phy1(devtree);
    result->values[13] = node;
    if (!node) {
        payload_stage(result, 0x20);
        return 0x20;
    }
    u32 invalid = 0, writes = 0;
    writes += apply_tunables(devtree, node, 41, "tunable_ATC0AXI2AF", &invalid);
    writes += apply_tunables(devtree, node, 41, "tunable_ATC0AXI2AF_WR_DIS", &invalid);
    writes += apply_tunables(devtree, node, 41, "tunable_ATC0AXI2AF_LOCK_LOCK", &invalid);
    writes += apply_tunables(devtree, node, 40, "tunable_ATC_FABRIC", &invalid);
    writes += apply_tunables(devtree, node, 43, "tunable_ATC_COMMON_CFG", &invalid);
    writes += apply_tunables(devtree, node, 42, "tunable_ATC0AXI2AF_LIOA", &invalid);
    writes += apply_tunables(devtree, node, 20, "tunable_LN0_RX_CFG_TX_OF_RXCLK", &invalid);
    writes += apply_tunables(devtree, node, 29, "tunable_LN1_RX_CFG_TX_OF_RXCLK", &invalid);
    writes += apply_tunables(devtree, node, 18, "tunable_LN0_RX_EQ_DFLT", &invalid);
    writes += apply_tunables(devtree, node, 27, "tunable_LN1_RX_EQ_DFLT", &invalid);
    writes += apply_tunables(devtree, node, 5, "tunable_AUS40CMN_SHM", &invalid);
    writes += apply_tunables(devtree, node, 8, "tunable_AUSPLL_CORE", &invalid);
    writes += apply_tunables(devtree, node, 10, "tunable_CIO4PLL_CORE", &invalid);
    result->values[12] = writes | ((u64)invalid << 32);
    if (invalid) {
        payload_stage(result, 0x30);
        return 0x30;
    }
    payload_stage(result, 3);

    u32 length;
    u64 base = row_address(4, &length);
    rmw(base + 0x00, 0x3f0, 0x1c0);
    rmw(base + 0x18, 0xf000, 0x3000);
    base = row_address(9, &length);
    rmw(base + 0x88, 0xff, 0x27);
    base = row_address(33, &length);
    rmw(base + 0x04, 0x38, 0x08);
    base = row_address(10, &length);
    rmw(base + 0xdc, 0x3fff, (payload_read32(base + 0xdc) & 0xf) | 0x1760);
    base = row_address(21, &length);
    rmw(base + 0xcc, 0x01f80000, 0x380000);
    base = row_address(30, &length);
    rmw(base + 0xcc, 0x01f80000, 0x380000);
    base = row_address(20, &length);
    rmw(base + 0x90, 0x01f80000, 0x380000);
    base = row_address(29, &length);
    rmw(base + 0x90, 0x01f80000, 0x380000);
    writes += apply_tunables(devtree, node, 8, "tunable_AUSPLL_CORE", &invalid);

    u32 flipped = arg & 1;
    if (flipped) {
        rmw(TOP + 0x6c, 0x014000fc, 0x28);
        rmw(TOP + 0x78, 0x0001ffff, 0x111);
    } else {
        rmw(TOP + 0x6c, 0x028000fc, 0x44);
        rmw(TOP + 0x78, 0x0001ffff, 0x110);
    }
    rmw(TOP + 0x6c, 3, 2);
    rmw(TOP + 0x0c, 0x2a, 0);
    udelay(1);
    txrx_remove_override(flipped);
    rmw(CFG + 0x08, 2, flipped ? 2 : 0);
    payload_stage(result, 4);

    int firmware = 0, management_error = 0;
    struct acio_rtkit rtkit = {0};
    if (arg & 2) {
        udelay(10);
        udelay(10);
        rmw(MXWRAP + 0x40, 0, 1);
        udelay(10);
        rmw(CPU + 0x114, 0, 1);
        if (!(payload_read32(MXWRAP + 0x28) & 0x10))
            payload_write32(MXWRAP + 0x28, 0x10);
        udelay(5000);
        firmware = wait_mask(TOP + 0x260, 1U << 10, 1U << 10, 1000000);
        if (arg & 4) {
            if (payload_read32(CPU + 0x114) & (1U << 17)) {
                rtkit.hello = 1;
                management_error = acio_send(0, (2ULL << 52) | (12ULL << 16) | 12);
            }
            u64 deadline = ticks() + frequency() * 3;
            while (!management_error && !rtkit.booted && (long)(ticks() - deadline) < 0) {
                int received = acio_receive(&rtkit);
                if (received < 0)
                    management_error = 1;
                else if (received > 0)
                    udelay(1000);
            }
            if (management_error)
                firmware = -2;
            else
                firmware = wait_mask(TOP + 0x260, 1U << 10, 1U << 10, 1000000);
        }
        if (!firmware) {
            rmw(CFG + 0x00, 0, 0x10);
            udelay(100);
            payload_stage(result, 5);
        } else {
            payload_stage(result, management_error ? 0x41 : 0x40);
        }
    }

    if ((arg & 16) && !firmware && !management_error) {
        usb2_host_init(devtree, node, &invalid, &writes);
        if (invalid) {
            result->values[12] = writes | ((u64)invalid << 32);
            payload_stage(result, 0x60);
            return 0x60;
        }
    }

    int native_status = 0, d0_status = 0;
    if ((arg & 8) && !firmware && !management_error) {
        rmw(GLOBAL(0xc110), 0x3000, 0x1000);
        native_status = native_mode2();
        if (!native_status)
            d0_status = power_d0();
        payload_stage(result, (native_status || (d0_status && d0_status != -1)) ? 0x50 : 6);
    }

    result->values[0] = payload_read32(USB2_BASE + 0x00);
    result->values[1] = payload_read32(USB2_BASE + 0x04);
    result->values[2] = payload_read32(USB2_BASE + 0x1c);
    result->values[3] = payload_read32(TOP + 0x6c);
    result->values[4] = payload_read32(TOP + 0x78);
    result->values[5] = usb2_utmi_count;
    result->values[6] = (u32)native_status;
    result->values[7] = (u32)d0_status;
    result->values[8] = (arg & 8) ? portsc(0x400) : payload_read32(TOP + 0x120);
    result->values[9] = (arg & 8) ? portsc(0x410) : payload_read32(TOP + 0x260);
    result->values[10] = payload_read32(TOP + 0x260);
    result->values[11] = payload_read32(MXWRAP + 0x44);
    result->values[12] = writes | ((u64)invalid << 32);
    result->values[13] = (u64)payload_read32(CPU + 0x110) |
                         ((u64)payload_read32(CPU + 0x114) << 32);
    if (arg & 4) {
        result->values[12] = rtkit.last_message;
        result->values[13] = rtkit.last_endpoint | ((u64)rtkit.messages << 8) |
                             ((u64)rtkit.hello << 16) | ((u64)rtkit.started << 17) |
                             ((u64)rtkit.booted << 18) | ((u64)rtkit.iop_power << 24) |
                             ((u64)rtkit.unhandled << 40) | ((u64)rtkit.eps << 48);
    } else if ((arg & 2) && !(payload_read32(CPU + 0x114) & (1U << 17))) {
        result->values[12] = payload_read64(CPU + 0x830);
        result->values[13] = (payload_read64(CPU + 0x838) & 0xff) |
                             ((u64)(payload_read32(CPU + 0x110) & 0xffffff) << 8) |
                             ((u64)(payload_read32(CPU + 0x114) & 0xffffff) << 32);
    }
    return management_error ? 0x41 : firmware ? 0x40 :
           (native_status || (d0_status && d0_status != -1)) ? 0x50 : 0;
}

#ifndef ACIO_NO_ENTRY
u64 payload_main(struct payload_result *result, u8 *workspace, u8 *devtree, u64 arg)
{
    return acio_payload_main(result, workspace, devtree, arg);
}
#endif
