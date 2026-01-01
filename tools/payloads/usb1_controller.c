// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include "result.h"
#include "openboot_xhci.h"
#include "usb_dwc3_regs.h"

#ifndef DART_BASE
#define DART_BASE 0x2aaf80000ULL
#endif
#ifndef DRD_BASE
#define DRD_BASE 0x2aa280000ULL
#endif
#ifndef PIPE_BASE
#define PIPE_BASE 0x2aaa84000ULL
#endif
#ifndef POWER_BASE
#define POWER_BASE 0x2aaa80000ULL
#endif
#ifndef CONFIG_BASE
#define CONFIG_BASE 0x2aa200000ULL
#endif
#ifndef DMA_BASE
#define DMA_BASE 0x10000000ULL
#endif
#define PAGE 0x4000ULL
#define GLOBAL(off) (DRD_BASE + (off))

static struct openboot_xhci *controller;

static void rmw(u64 address, u32 clear, u32 set)
{
    payload_write32(address, (payload_read32(address) & ~clear) | set);
}

static void cache_clean(const void *address, u64 length)
{
    u64 start = (u64)address & ~63ULL;
    for (u64 at = start; at < (u64)address + length; at += 64)
        asm volatile("dc civac, %0" ::"r"(at) : "memory");
    asm volatile("dsb sy" ::: "memory");
}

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

static void delay_ms(u32 milliseconds)
{
    u64 deadline = ticks() + (u64)milliseconds * frequency() / 1000;
    while ((long)(ticks() - deadline) < 0)
        ;
}

static int wait_mask(u64 address, u32 mask, u32 expected, u32 milliseconds)
{
    for (u32 i = 0; i < milliseconds; i++) {
        if ((payload_read32(address) & mask) == expected)
            return 0;
        delay_ms(1);
    }
    return -1;
}

static u64 map_dma(void *context, void *address)
{
    (void)context;
    u64 base = (u64)controller;
    u64 va = (u64)address;
    if (va < base || va >= base + sizeof(*controller))
        return 0;
#if defined(DART_BYPASS) || defined(DART_IDENTITY)
    return va;
#else
    return DMA_BASE + va - base;
#endif
}

static void notify_dma(struct openboot_xhci *xhci, u32 target)
{
    (void)target;
    cache_clean(xhci, sizeof(*xhci));
}

static void sync_dma(struct openboot_xhci *xhci, int invalidate)
{
    if (invalidate) {
        cache_clean(xhci->event_ring, sizeof(xhci->event_ring));
        cache_clean(xhci->data_buffer, sizeof(xhci->data_buffer));
    } else {
        cache_clean(xhci, sizeof(*xhci));
    }
}

static void reset_dwc3(struct openboot_xhci *xhci)
{
    (void)xhci;
    rmw(GLOBAL(0xcd38), 0xffff0000, 0x0f800000);
    rmw(GLOBAL(0xcd38), 0x0000ffff, 0x00000f80);
    rmw(GLOBAL(0xcd3c), 0xffff0000, 0x0fc00000);
    rmw(GLOBAL(0xcd3c), 0x0000ffff, 0x00000fc0);
    rmw(GLOBAL(0xcd40), 0x00ff0000, 0x00140000);
    rmw(GLOBAL(0xcd40), 0x0000ff00, 0x00000a00);
    rmw(GLOBAL(0xcd40), 0x000000ff, 0x00000010);
    rmw(GLOBAL(DWC3_GCTL), 0xfff80000, 0x00680000);
    rmw(GLOBAL(DWC3_GCTL), 0, 0x2);
    rmw(GLOBAL(DWC3_GUSB2PHYCFG(0)), 0x40, 0);
    rmw(GLOBAL(DWC3_GUSB3PIPECTL(0)), 0x20000, 0);
    rmw(GLOBAL(DWC3_GCTL), 0x3000, 0x1000);
    u32 iteration = 0;
    while ((payload_read32(CONFIG_BASE) & 0x8000) && iteration++ < 50)
        delay_ms(1);
    if (!(payload_read32(CONFIG_BASE) & 0x8000)) {
        rmw(GLOBAL(DWC3_GUSB3PIPECTL(0)), 0, 0x20000);
        rmw(GLOBAL(DWC3_GUSB2PHYCFG(0)), 0, 0x40);
        rmw(PIPE_BASE + 0x20, 0, 0x8000);
    }
}

static void host_tunables(void)
{
    rmw(PIPE_BASE + 0x44, 0x4, 0x4);
    rmw(GLOBAL(0xc164), 0x2, 0);
    rmw(GLOBAL(0xc104), 0x0001ef00, 0x00002f00);
    rmw(GLOBAL(0xc11c), 0x00000100, 0);
    rmw(GLOBAL(0xc12c), 0x000a07ff, 0x000800c8);
    rmw(GLOBAL(0xc200), 0x02000100, 0x02000100);
    rmw(GLOBAL(0xc604), 0x00001000, 0);
    rmw(GLOBAL(0xc628), 0xff0000ff, 0x06000006);
    rmw(GLOBAL(0xc62c), 0xff0000ff, 0x08000008);
    rmw(GLOBAL(0xc680), 0xffffffff, 0x6f000006);
    rmw(GLOBAL(0xc684), 0xffffffff, 0x00060000);
    rmw(GLOBAL(0xcd40), 0x00ff0000, 0x001e0000);
    rmw(CONFIG_BASE + 0x20, 0xff, 0x1b);
    rmw(GLOBAL(0xc680), 0x2000, 0);
    rmw(GLOBAL(DWC3_GUSB2PHYCFG(0)), 0x40, 0);
    rmw(GLOBAL(DWC3_GUSB3PIPECTL(0)), 0x20000, 0);
}

static int native_mode2(void)
{
    return (payload_read32(PIPE_BASE + 0x0c) & 0x70) == 0x10 ? 0 : -74;
}

static int power_d0(void)
{
    rmw(PIPE_BASE + 0x1c, 1U << 4, 1U << 0);
    rmw(POWER_BASE + 0x10, 0xf, 0);
    rmw(POWER_BASE + 0x00, 0x30, 0);
    asm volatile("dsb sy" ::: "memory");
    rmw(PIPE_BASE + 0x1c, 0, 1U << 0);
    int status = wait_mask(POWER_BASE + 0x08, 1, 1, 200);
    rmw(POWER_BASE + 0x14, 0xf, 0xd);
    if ((payload_read32(PIPE_BASE + 0x0c) & 3) != 2 &&
        wait_mask(CONFIG_BASE + 0x28, 1U << 30, 1U << 30, 100))
        return -61;
    return status;
}

static u64 pte(u64 pa)
{
    /* m1n1 dart.c t8110: SP_START=0 (63:52), SP_END=0xfff (51:40),
     * offset field = PA[41:14] at bits [37:10] (== PA>>4 & mask for PA<2^42), valid */
    return (0xfffULL << 40) | ((pa >> 4) & 0x3ffffffc00ULL) | 1;
}

static void dart_tunables(void)
{
    rmw(DART_BASE + 0x20c, 0x80000121, 0x80000121);
    rmw(DART_BASE + 0x220, 0x0f0f, 0x0f0f);
    rmw(DART_BASE + 0x224, 0xffff, 0x0909);
    rmw(DART_BASE + 0x300, 0x1f31, 0x0001);
    rmw(DART_BASE + 0x308, 0x3ffffffc, 0x10000000);
    rmw(DART_BASE + 0x310, 0x3ffffffc, 0x3ffffffc);
#ifndef DART_INSTANCE0
    rmw(DART_BASE + 0x1810, 0xff, 0x40);
#endif
}

static int dart_init(u8 *workspace, u32 four_level)
{
    (void)four_level;
    dart_tunables();
    /* m1n1 dart.c walk: TTBR table[IOVA[35:25]] -> L2 table[IOVA[24:14]] -> leaf.
     * IOVA must stay < 2^36 (ttbr_count == 1 on t8110). */
    u64 *root = (u64 *)workspace;
    u64 *l2 = (u64 *)(workspace + PAGE);
    u64 dma_base = DMA_BASE;
    root[(dma_base >> 25) & 0x7ff] = pte((u64)l2);
    u64 pages = (sizeof(*controller) + PAGE - 1) / PAGE;
    for (u64 page = 0; page < pages; page++)
        l2[((dma_base + page * PAGE) >> 14) & 0x7ff] = pte((u64)controller + page * PAGE);
    cache_clean(workspace, 3 * PAGE);
    cache_clean(controller, sizeof(*controller));
    payload_write32(DART_BASE + 0xc00, 2);
    payload_write32(DART_BASE + 0x1404, 1 | ((((u64)root >> 14) & 0xfffffffULL) << 2));
    payload_write32(DART_BASE + 0x1004, 1);
    payload_write32(DART_BASE + 0x200, 4);
    payload_write32(DART_BASE + 0x208, 4);
    payload_write32(DART_BASE + 0x80, 0x101);
    for (u32 wait = 0; wait < 100000; wait++) {
        if (!(payload_read32(DART_BASE + 0x80) & 0x80000000))
            break;
        if (wait == 99999)
            return -1;
    }
    return 0;
}

static int port_reset(void)
{
    u32 value = 0;
    for (u32 i = 0; i < 2000; i++) {
        u32 hs = payload_read32((u64)controller->operational + 0x400);
        u32 ss = payload_read32((u64)controller->operational + 0x410);
        controller->root_port = (hs & 1) ? 1 : (ss & 1) ? 2 : 1;
        value = controller->root_port == 1 ? hs : ss;
        if (value & 1)
            break;
        delay_ms(1);
    }
    if (!(value & 1))
        return -50;
    if (value & 2)
        return 0;
    u64 portsc = (u64)controller->operational + 0x400 + (controller->root_port - 1) * 0x10;
    rmw(portsc, 0, 1U << 4);
    for (u32 i = 0; i < 1000; i++) {
        value = payload_read32(portsc);
        if (!(value & (1U << 4)) && (value & 2))
            return 0;
        delay_ms(1);
    }
    return -51;
}

u64 acio_payload_main(struct payload_result *result, u8 *workspace, u8 *devtree, u64 arg);

static u64 setup_state[14];

u64 payload_main(struct payload_result *result, u8 *workspace, u8 *devtree, u64 arg)
{
    (void)arg;
    result->magic = PAYLOAD_MAGIC;
    controller = (struct openboot_xhci *)(workspace + 0x20000);
    result->values[0] = payload_read32(DRD_BASE + 0xc120);
    result->values[1] = payload_read32(DART_BASE + 0x1004);
    result->values[2] = payload_read32(DART_BASE + 0x1404);
    result->values[3] = payload_read32(DART_BASE + 0x200);
    u32 params3 = payload_read32(DART_BASE + 0x08);
#ifdef DART_FORCE_3LEVEL
    u32 four_level = 0;
#else
    u32 four_level = ((params3 >> 16) & 0x3f) > 36;
#endif
    result->values[4] = params3;
    payload_stage(result, 1);
    if (dart_init(workspace, four_level)) {
        payload_stage(result, 0x20);
        return 0x20;
    }
    result->values[5] = payload_read32(DART_BASE + 0x1404);
    result->values[6] = payload_read32(DART_BASE + 0x1004);
    payload_stage(result, 2);
    rmw(GLOBAL(DWC3_GCTL), DWC3_GCTL_PRTCAPDIR(DWC3_GCTL_PRTCAP_OTG),
        DWC3_GCTL_PRTCAPDIR(DWC3_GCTL_PRTCAP_HOST));
    controller->context = 0;
    controller->mmio = (u32 *)DRD_BASE;
    controller->map = map_dma;
    controller->notify = notify_dma;
    controller->reset = reset_dwc3;
    controller->sync = sync_dma;
    controller->root_port = 1;
    int status = openboot_xhci_init(controller);
    result->values[7] = (u32)status;
    if (status) {
        result->values[9] = payload_read32((u64)controller->operational);
        result->values[10] = payload_read32((u64)controller->operational + 4);
        result->values[11] = controller->command_ring_iova;
        result->values[12] = controller->event_ring_iova;
        result->values[13] = controller->completion_operation;
        return (u32)status;
    }
    u64 runtime = (u64)controller->runtime;
    setup_state[0] = payload_read32((u64)controller->operational);
    setup_state[1] = payload_read32((u64)controller->operational + 4);
    setup_state[2] = payload_read32((u64)controller->operational + 0x38);
    setup_state[3] = payload_read32((u64)controller->operational + 0x30);
    setup_state[4] = payload_read32((u64)controller->operational + 0x34);
    setup_state[5] = payload_read32((u64)controller->operational + 0x18);
    setup_state[6] = payload_read32((u64)controller->operational + 0x1c);
    setup_state[7] = payload_read32(runtime + 0x28);
    setup_state[8] = payload_read32(runtime + 0x38);
    setup_state[9] = payload_read32(runtime + 0x3c);
    setup_state[10] = payload_read32(runtime + 0x30);
    setup_state[11] = payload_read32(runtime + 0x34);
    setup_state[12] = payload_read32(POWER_BASE + 0x08);
    setup_state[13] = payload_read32(PIPE_BASE + 0x0c);
    host_tunables();
    payload_stage(result, 3);
    status = acio_payload_main(result, workspace, devtree, 31);
    result->values[7] = (u32)status;
    if (status)
        return (u32)status;
    payload_stage(result, 4);
    controller->operational[0] = 1;
    status = wait_mask((u64)controller->operational + 4, 1, 0, 100);
    if (status) {
        for (u32 i = 0; i < 14; i++)
            result->values[i] = setup_state[i];
        return (u32)status;
    }
    payload_stage(result, 5);
    status = port_reset();
    result->values[9] = (u32)status;
    result->values[10] = payload_read32((u64)controller->operational + 0x400);
    result->values[11] = payload_read32((u64)controller->operational + 0x410);
    result->values[12] = controller->root_port;
    result->values[13] = payload_read32((u64)controller->operational + 4);
    if (status)
        return (u32)status;
    payload_stage(result, 6);
    status = openboot_xhci_enable_slot(controller);
    result->values[9] = (u32)status;
    if (status) {
        result->values[10] = controller->completion_address;
        result->values[11] = controller->completion_status;
        result->values[12] = controller->completion_control;
        result->values[13] = controller->completion_operation;
        return (u32)status;
    }
    delay_ms(20);
    status = openboot_xhci_address_device(controller, 3, 64, 0);
    result->values[10] = (u32)status;
    if (status)
        return (u32)status;
    delay_ms(10);
    u8 descriptor[18];
    status = openboot_xhci_get_device_descriptor(controller, descriptor, sizeof(descriptor));
    result->values[11] = (u32)status;
    result->values[12] = (u32)descriptor[0] | ((u32)descriptor[1] << 8) |
                         ((u32)descriptor[2] << 16) | ((u32)descriptor[3] << 24);
    result->values[13] = (u32)descriptor[4] | ((u32)descriptor[5] << 8) |
                         ((u32)descriptor[6] << 16) | ((u32)descriptor[7] << 24);
    if (status)
        return (u32)status;
    payload_stage(result, 7);
    return 0;
}
