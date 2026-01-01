/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

/* Bounded xHCI controller skeleton: reset, ring/context setup, Enable Slot and
 * Address Device. DMA mapping is injected by the platform, never assumed. */

#ifdef RAW_USB_HOST

#include "openboot_xhci.h"

#ifndef OPENBOOT_HOST_TEST
#include "ui.h"
#define XHCI_CP(id) ui_checkpoint(id)
#else
#define XHCI_CP(id) ((void)0)
#endif

#ifndef OPENBOOT_HOST_TEST
#pragma clang section text=".boot_exec.openboot_xhci"
#define OPENBOOT_BTI __attribute__((target("branch-protection=bti"), noinline))
#else
#define OPENBOOT_BTI
#endif

#define XHCI_USBCMD 0
#define XHCI_USBSTS 1
#define XHCI_CRCR 6
#define XHCI_DCBAAP 12
#define XHCI_CONFIG 14
#define XHCI_DNCTRL 5
#define XHCI_ERSTSZ 10
#define XHCI_ERSTBA 12
#define XHCI_ERDP 14
#define XHCI_IMAN 8
#define XHCI_IMOD 9
#define XHCI_CHAIN (1U << 4)
#define XHCI_IOC (1U << 5)
#define XHCI_IDT (1U << 6)
#define XHCI_TC (1U << 1)
#define XHCI_CMD_RS 1U
#define XHCI_CMD_HCRST (1U << 1)
#define XHCI_STS_HCH 1U
#define XHCI_STS_CNR (1U << 11)

__attribute__((disable_tail_calls))
static uint64_t xhci_map(struct openboot_xhci *xhci, void *address)
{
    return xhci->map(xhci->context, address);
}

static void xhci_zero(void *buffer, size_t size)
{
    uint8_t *bytes = buffer;
    for (size_t index = 0; index < size; index++)
        bytes[index] = 0;
}

/* A Setup Stage TRB carries the eight setup bytes inline: with IDT=1 the TRB
 * Parameter IS the setup packet, not a pointer to it. Chain is reserved-zero. */
static uint64_t xhci_setup_immediate(const uint8_t *setup)
{
    uint64_t value = 0;
    for (uint32_t index = 0; index < 8; index++)
        value |= (uint64_t)setup[index] << (8 * index);
    return value;
}

/* Command and transfer timeouts are wall-clock: 2 s from the doorbell. They were 1,000,000 spins of a loop that cleaned the whole event ring and
 * data buffer (1-2 s); a spin is now one 16 B event line, so the count no longer measures time. 2 s is the top of that old range, enough for a
 * flash or page-cache hiccup of the gadget in the middle of a long read. The host build has no counter: each read of the fake clock moves it by
 * openboot_xhci_host_step ticks and a second is 1,000,000 ticks, so the tests choose how many spins a timeout takes. */
#define XHCI_TIMEOUT_SECONDS 2
#ifdef __aarch64__
static uint64_t xhci_ticks(void)
{
    uint64_t now;
    asm volatile("mrs %0, cntvct_el0" : "=r"(now));
    return now;
}
static uint64_t xhci_ticks_per_second(void)
{
    uint64_t frequency;
    asm volatile("mrs %0, cntfrq_el0" : "=r"(frequency));
    return frequency;
}
#else
uint64_t openboot_xhci_host_ticks;
uint64_t openboot_xhci_host_step = 1;
static uint64_t xhci_ticks(void)
{
    return openboot_xhci_host_ticks += openboot_xhci_host_step;
}
static uint64_t xhci_ticks_per_second(void)
{
    return 1000000;
}
#endif
static uint64_t xhci_deadline(void)
{
    return xhci_ticks() + XHCI_TIMEOUT_SECONDS * xhci_ticks_per_second();
}
static int xhci_expired(uint64_t deadline)
{
    return (int64_t)(xhci_ticks() - deadline) >= 0;
}

static int xhci_wait(volatile uint32_t *registers, uint32_t index, uint32_t mask, uint32_t expected)
{
#ifdef __aarch64__
    uint64_t start, frequency;
    asm volatile("mrs %0, cntvct_el0" : "=r"(start));
    asm volatile("mrs %0, cntfrq_el0" : "=r"(frequency));
    uint64_t deadline = start + frequency / 10;
    do {
        if ((registers[index] & mask) == expected)
            return 0;
        asm volatile("mrs %0, cntvct_el0" : "=r"(start));
    } while ((long)(start - deadline) < 0);
#else
    for (uint32_t iteration = 0; iteration < 1000000; iteration++) {
        if ((registers[index] & mask) == expected)
            return 0;
    }
#endif
    return OPENBOOT_XHCI_ERR_IO;
}

static void xhci_consume_event(struct openboot_xhci *xhci, uint32_t event)
{
    uint32_t next = (event + 1) & 0xff;
    if (!next)
        xhci->event_cycle ^= 1;
    xhci->event_index = next;
    uint64_t erdp = xhci->event_ring_iova + (uint64_t)next * 16;
    *(volatile uint64_t *)(xhci->runtime + XHCI_ERDP) = erdp;
}

static int xhci_ring_can_enqueue(uint32_t index, uint32_t count)
{
    return index + count <= 255; /* entry 255 is always the Link TRB */
}

static void xhci_ring_prepare(struct openboot_xhci_trb *ring, uint32_t index, uint32_t count,
                              uint32_t cycle, uint64_t ring_iova)
{
    if (index + count == 255) {
        ring[255].address = ring_iova;
        ring[255].control = (6U << 10) | XHCI_TC | cycle;
    }
}

static void xhci_ring_advance(uint32_t *index, uint32_t *cycle, uint32_t count)
{
    if (*index + count == 255) {
        *index = 0;
        *cycle ^= 1;
    } else {
        *index += count;
    }
}

static void xhci_reset_transfer_ring(struct openboot_xhci_trb *ring, uint32_t *index,
                                     uint32_t *cycle, uint64_t ring_iova)
{
    xhci_zero(ring, 0x4000);
    *index = 0;
    *cycle = 1;
    ring[255].address = ring_iova;
    ring[255].control = (6U << 10) | XHCI_TC | 1;
}

static void xhci_sync(struct openboot_xhci *xhci, const void *address, size_t length, int invalidate)
{
    if (xhci->sync && length)
        xhci->sync(xhci, address, length, invalidate);
}

/* Everything the controller owns, before a doorbell of a command or a control transfer. */
static void xhci_sync_all(struct openboot_xhci *xhci)
{
    xhci_sync(xhci, xhci, sizeof(*xhci), 0);
}

/* The event the poll waits for: the one entry the controller writes next. */
static void xhci_sync_event(struct openboot_xhci *xhci)
{
    xhci_sync(xhci, &xhci->event_ring[xhci->event_index], sizeof(struct openboot_xhci_trb), 1);
}

/* The TRBs a transfer wrote: the ones at index and the Link TRB when the ring closes behind them. */
static void xhci_sync_ring(struct openboot_xhci *xhci, struct openboot_xhci_trb *ring, uint32_t index, uint32_t count)
{
    xhci_sync(xhci, ring + index, count * sizeof(*ring), 0);
    if (index + count == 255)
        xhci_sync(xhci, ring + 255, sizeof(*ring), 0);
}

static int xhci_command(struct openboot_xhci *xhci, uint32_t type, uint64_t address,
                        uint32_t slot, uint32_t flags, uint32_t *completion_slot)
{
    xhci->completion_operation = type;
    uint32_t index = xhci->command_index;
    if (!xhci_ring_can_enqueue(index, 1))
        return OPENBOOT_XHCI_ERR_IO;
    struct openboot_xhci_trb *trb = &xhci->command_ring[index];
    trb->address = address;
    trb->status = 0;
    trb->control = (type << 10) | (slot << 24) | flags | xhci->command_cycle;
    xhci_ring_prepare(xhci->command_ring, index, 1, xhci->command_cycle,
                      xhci->command_ring_iova);

    xhci_sync_all(xhci);
    XHCI_CP(176);
    if (xhci->doorbell)
        xhci->doorbell[0] = 0;
    if (xhci->notify)
        xhci->notify(xhci, 0);
    XHCI_CP(177);

    for (uint64_t deadline = xhci_deadline();; ) {
        if (xhci_expired(deadline))
            break;
        xhci_sync_event(xhci);
        uint32_t event = xhci->event_index;
        struct openboot_xhci_trb *completion = &xhci->event_ring[event];
        if ((completion->control & 1) != xhci->event_cycle)
            continue;
        int match = ((completion->control >> 10) & 0x3f) == 33 &&
                    completion->address == xhci->command_ring_iova + (uint64_t)index * 16;
        int result = match && (completion->status >> 24) != 1 ? OPENBOOT_XHCI_ERR_DEVICE : 0;
        if (match) {
            xhci->completion_address = completion->address;
            xhci->completion_status = completion->status;
            xhci->completion_control = completion->control;
            XHCI_CP(178);
            if (completion_slot)
                *completion_slot = completion->control >> 24;
            xhci_ring_advance(&xhci->command_index, &xhci->command_cycle, 1);
        }
        xhci_consume_event(xhci, event);
        if (match)
            return result;
    }
    XHCI_CP(179);
    return OPENBOOT_XHCI_ERR_IO;
}

int openboot_xhci_init(struct openboot_xhci *xhci)
{
    if (!xhci || !xhci->mmio || !xhci->map)
        return OPENBOOT_XHCI_ERR_ARGUMENT;
    uint32_t caplength = xhci->mmio[0] & 0xff;
    if (!caplength || caplength > 0x100)
        return OPENBOOT_XHCI_ERR_FORMAT;
    xhci->operational = xhci->mmio + caplength / 4;
    xhci->runtime = xhci->mmio + (xhci->mmio[0x18 / 4] & 0xffffffe0) / 4;
    xhci->doorbell = xhci->mmio + (xhci->mmio[0x14 / 4] & ~3U) / 4;

    xhci->operational[XHCI_USBCMD] &= ~XHCI_CMD_RS;
    if ((xhci->completion_operation = __LINE__, xhci_wait(xhci->operational, XHCI_USBSTS, XHCI_STS_HCH, XHCI_STS_HCH)))
        return OPENBOOT_XHCI_ERR_IO;
    if ((xhci->completion_operation = __LINE__, xhci_wait(xhci->operational, XHCI_USBSTS, XHCI_STS_CNR, 0)))
        return OPENBOOT_XHCI_ERR_IO;
    xhci->operational[XHCI_USBCMD] = XHCI_CMD_HCRST;
    if (xhci->reset)
        xhci->reset(xhci);
    if ((xhci->completion_operation = __LINE__, xhci_wait(xhci->operational, XHCI_USBCMD, XHCI_CMD_HCRST, 0)))
        return OPENBOOT_XHCI_ERR_IO;

    uint32_t slots = xhci->mmio[0x04 / 4] & 0xff;
    uint32_t scratchpads = (((xhci->mmio[0x08 / 4] >> 27) & 0x1f) << 5) |
                           ((xhci->mmio[0x08 / 4] >> 21) & 0x1f);
    if (!slots || slots > OPENBOOT_XHCI_MAX_SLOTS || scratchpads > OPENBOOT_XHCI_MAX_SCRATCHPADS)
        return OPENBOOT_XHCI_ERR_UNSUPPORTED;
    xhci->context_size = (xhci->mmio[0x1c / 4] & 4) ? 64 : 32;
    xhci->root_port = 1;
    xhci->slot_id = 0;
    xhci->bulk_out_dci = 0;
    xhci->bulk_in_dci = 0;
    xhci->command_index = 0;
    xhci->event_index = 0;
    xhci->command_cycle = 1;
    xhci->event_cycle = 1;
    xhci->ep0_index = 0;
    xhci->ep0_cycle = 1;
    xhci->bulk_out_index = 0;
    xhci->bulk_out_cycle = 1;
    xhci->bulk_in_index = 0;
    xhci->bulk_in_cycle = 1;

    xhci_zero(xhci->command_ring, sizeof(xhci->command_ring));
    xhci_zero(xhci->event_ring, sizeof(xhci->event_ring));
    xhci_zero(xhci->device_context, sizeof(xhci->device_context));
    xhci_zero(xhci->input_context, sizeof(xhci->input_context));
    xhci_zero(xhci->ep0_ring, sizeof(xhci->ep0_ring));
    xhci_zero(xhci->bulk_out_ring, sizeof(xhci->bulk_out_ring));
    xhci_zero(xhci->bulk_in_ring, sizeof(xhci->bulk_in_ring));
    xhci_zero(xhci->dcbaap, sizeof(xhci->dcbaap));
    xhci->command_ring_iova = xhci_map(xhci, xhci->command_ring);
    xhci->event_ring_iova = xhci_map(xhci, xhci->event_ring);
    xhci->device_context_iova = xhci_map(xhci, xhci->device_context);
    xhci->input_context_iova = xhci_map(xhci, xhci->input_context);
    xhci->ep0_ring_iova = xhci_map(xhci, xhci->ep0_ring);
    xhci->bulk_out_ring_iova = xhci_map(xhci, xhci->bulk_out_ring);
    xhci->bulk_in_ring_iova = xhci_map(xhci, xhci->bulk_in_ring);
    xhci->data_buffer_iova = xhci_map(xhci, xhci->data_buffer);
    if (!xhci->command_ring_iova || !xhci->event_ring_iova || !xhci->device_context_iova ||
        !xhci->input_context_iova || !xhci->ep0_ring_iova || !xhci->bulk_out_ring_iova ||
        !xhci->bulk_in_ring_iova || !xhci->data_buffer_iova)
        return OPENBOOT_XHCI_ERR_IO;

    if (scratchpads) {
        uint64_t scratch_array_iova = xhci_map(xhci, xhci->scratch_array);
        if (!scratch_array_iova)
            return OPENBOOT_XHCI_ERR_IO;
        xhci->dcbaap[0] = scratch_array_iova;
        for (uint32_t index = 0; index < scratchpads; index++) {
            xhci->scratch_array[index] = xhci_map(xhci, xhci->scratchpad[index]);
            if (!xhci->scratch_array[index])
                return OPENBOOT_XHCI_ERR_IO;
        }
    }
    xhci->command_ring[255].address = xhci->command_ring_iova;
    xhci->command_ring[255].control = (6U << 10) | XHCI_TC | 1;
    ((struct openboot_xhci_trb *)xhci->ep0_ring)[255].address = xhci->ep0_ring_iova;
    ((struct openboot_xhci_trb *)xhci->ep0_ring)[255].control = (6U << 10) | XHCI_TC | 1;
    ((struct openboot_xhci_trb *)xhci->bulk_out_ring)[255].address = xhci->bulk_out_ring_iova;
    ((struct openboot_xhci_trb *)xhci->bulk_out_ring)[255].control = (6U << 10) | XHCI_TC | 1;
    ((struct openboot_xhci_trb *)xhci->bulk_in_ring)[255].address = xhci->bulk_in_ring_iova;
    ((struct openboot_xhci_trb *)xhci->bulk_in_ring)[255].control = (6U << 10) | XHCI_TC | 1;
    xhci->erst[0].base = xhci->event_ring_iova;
    xhci->erst[0].size = 256;
    xhci->erst[0].reserved = 0;

    *(volatile uint64_t *)(xhci->operational + XHCI_DCBAAP) = xhci_map(xhci, xhci->dcbaap);
    *(volatile uint64_t *)(xhci->operational + XHCI_CRCR) = xhci->command_ring_iova | 1;
    xhci->operational[XHCI_CONFIG] = slots;
    xhci->operational[XHCI_DNCTRL] = 2;
    xhci->runtime[XHCI_ERSTSZ] = 1;
    *(volatile uint64_t *)(xhci->runtime + XHCI_ERDP) = xhci->event_ring_iova;
    *(volatile uint64_t *)(xhci->runtime + XHCI_ERSTBA) = xhci_map(xhci, xhci->erst);
    xhci->runtime[XHCI_IMOD] = 0x140;
    xhci->runtime[XHCI_IMAN] = 2;
    xhci_sync_all(xhci);
#ifdef OPENBOOT_XHCI_CORE_ONLY
    return 0;
#else
    xhci->operational[XHCI_USBCMD] = XHCI_CMD_RS;
    return (xhci->completion_operation = __LINE__, xhci_wait(xhci->operational, XHCI_USBSTS, XHCI_STS_HCH, 0));
#endif
}

int openboot_xhci_enable_slot(struct openboot_xhci *xhci)
{
    if (!xhci || !xhci->command_ring_iova)
        return OPENBOOT_XHCI_ERR_ARGUMENT;
    XHCI_CP(170);
    int result = xhci_command(xhci, 9, 0, 0, 0, &xhci->slot_id);
    XHCI_CP(171);
    if (!result) {
        if (!xhci->slot_id || xhci->slot_id > OPENBOOT_XHCI_MAX_SLOTS)
            return OPENBOOT_XHCI_ERR_FORMAT;
        xhci->dcbaap[xhci->slot_id] = xhci->device_context_iova;
    }
    return result;
}

int openboot_xhci_address_device(struct openboot_xhci *xhci, uint32_t speed,
                                 uint32_t max_packet_size, uint32_t bsr)
{
    if (!xhci || !xhci->slot_id || !max_packet_size)
        return OPENBOOT_XHCI_ERR_ARGUMENT;
    XHCI_CP(172);
    xhci_zero(xhci->input_context, sizeof(xhci->input_context));
    uint32_t *input = (uint32_t *)xhci->input_context;
    input[1] = 3;
    uint32_t *slot = (uint32_t *)(xhci->input_context + xhci->context_size);
    slot[0] = (1U << 27) | (speed << 20);
    slot[1] = xhci->root_port << 16;
    uint32_t *ep0 = (uint32_t *)(xhci->input_context + 2 * xhci->context_size);
    ep0[1] = (max_packet_size << 16) | (4U << 3) | (3U << 1);
    ep0[2] = (uint32_t)(xhci->ep0_ring_iova | 1);
    ep0[3] = (uint32_t)(xhci->ep0_ring_iova >> 32);
    ep0[4] = 8; /* Average TRB Length is 8 for control endpoints; ep0[6] is reserved. */
    int result = xhci_command(xhci, 11, xhci->input_context_iova, xhci->slot_id, bsr << 9, 0);
    XHCI_CP(173);
    return result;
}

static int xhci_transfer_event(struct openboot_xhci *xhci, uint64_t expected_address,
                               uint64_t data_address, uint32_t dci, uint32_t requested,
                               size_t *actual)
{
    size_t data_actual = requested;
    int have_data_actual = 0;
    for (uint64_t deadline = xhci_deadline();; ) {
        if (xhci_expired(deadline))
            break;
        xhci_sync_event(xhci);
        uint32_t event = xhci->event_index;
        struct openboot_xhci_trb *completion = &xhci->event_ring[event];
        if ((completion->control & 1) != xhci->event_cycle)
            continue;
        xhci->transfer_address = completion->address;
        xhci->transfer_status = completion->status;
        xhci->transfer_control = completion->control;
        int endpoint_event = ((completion->control >> 10) & 0x3f) == 32 &&
                             (completion->control >> 24) == xhci->slot_id &&
                             ((completion->control >> 16) & 0x1f) == dci;
        int match = endpoint_event && completion->address == expected_address;
        int data_match = data_address && endpoint_event && completion->address == data_address;
        int setup_match = endpoint_event && completion->address + 2 * 16 == expected_address;
        uint32_t code = completion->status >> 24;
        uint32_t residual = completion->status & 0xffffff;
        if (setup_match && code != 1 && code != 13) {
            xhci_consume_event(xhci, event);
            return OPENBOOT_XHCI_ERR_DEVICE;
        }
        if (match || data_match) {
            if ((code != 1 && code != 13) || residual > requested) {
                xhci_consume_event(xhci, event);
                return OPENBOOT_XHCI_ERR_DEVICE;
            }
            if (data_match) {
                data_actual = requested - residual;
                have_data_actual = 1;
            } else {
                *actual = have_data_actual ? data_actual : requested - residual;
            }
        }
        xhci_consume_event(xhci, event);
        if (match)
            return 0;
    }
    return OPENBOOT_XHCI_ERR_IO;
}

int openboot_xhci_get_device_descriptor(struct openboot_xhci *xhci, void *buffer,
                                        uint32_t length)
{
    if (!xhci || !xhci->slot_id || !buffer || !length || length > sizeof(xhci->data_buffer))
        return OPENBOOT_XHCI_ERR_ARGUMENT;
    struct openboot_xhci_trb *ring = (void *)xhci->ep0_ring;
    xhci->control_setup[0] = 0x80;
    xhci->control_setup[1] = 6; /* GET_DESCRIPTOR */
    xhci->control_setup[2] = 0;
    xhci->control_setup[3] = 1;
    xhci->control_setup[4] = 0;
    xhci->control_setup[5] = 0;
    xhci->control_setup[6] = length & 0xff;
    xhci->control_setup[7] = length >> 8;

    uint32_t index = xhci->ep0_index;
    uint32_t cycle = xhci->ep0_cycle;
    if (!xhci_ring_can_enqueue(index, 3))
        return OPENBOOT_XHCI_ERR_IO;
    struct openboot_xhci_trb *trb = ring + index;
    trb[0].address = xhci_setup_immediate(xhci->control_setup);
    trb[0].status = 8;
    trb[0].control = (2U << 10) | (3U << 16) | XHCI_IDT | cycle;
    trb[1].address = xhci->data_buffer_iova;
    trb[1].status = length;
    trb[1].control = (3U << 10) | (1U << 16) | cycle;
    trb[2].address = 0;
    trb[2].status = 0;
    trb[2].control = (4U << 10) | XHCI_IOC | cycle;
    xhci_ring_prepare(ring, index, 3, cycle, xhci->ep0_ring_iova);

    xhci_sync_all(xhci);
    if (xhci->doorbell)
        xhci->doorbell[xhci->slot_id] = 1;
    if (xhci->notify)
        xhci->notify(xhci, 1);
    size_t actual = 0;
    XHCI_CP(174);
    int result = xhci_transfer_event(xhci, xhci->ep0_ring_iova + (uint64_t)(index + 2) * 16,
                                     xhci->ep0_ring_iova + (uint64_t)(index + 1) * 16,
                                     1, length, &actual);
    XHCI_CP(175);
    if (result)
        return result;
    xhci_ring_advance(&xhci->ep0_index, &xhci->ep0_cycle, 3);
    if (actual != length)
        return OPENBOOT_XHCI_ERR_IO;
    uint8_t *output = buffer;
    xhci_sync(xhci, xhci->data_buffer, length, 1);
    for (uint32_t index = 0; index < length; index++)
        output[index] = xhci->data_buffer[index];
    return 0;
}

static int xhci_control_custom(struct openboot_xhci *xhci, uint8_t request_type, uint8_t request,
                               uint16_t value, uint16_t index, void *buffer, uint32_t length)
{
    if (!xhci || !xhci->slot_id || (!buffer && length) || length > sizeof(xhci->data_buffer))
        return OPENBOOT_XHCI_ERR_ARGUMENT;
    struct openboot_xhci_trb *ring = (void *)xhci->ep0_ring;
    xhci->control_setup[0] = request_type;
    xhci->control_setup[1] = request;
    xhci->control_setup[2] = value & 0xff;
    xhci->control_setup[3] = value >> 8;
    xhci->control_setup[4] = index & 0xff;
    xhci->control_setup[5] = index >> 8;
    xhci->control_setup[6] = length & 0xff;
    xhci->control_setup[7] = length >> 8;

    uint32_t ring_index = xhci->ep0_index;
    uint32_t cycle = xhci->ep0_cycle;
    uint32_t count = length ? 3 : 2;
    if (!xhci_ring_can_enqueue(ring_index, 3))
        return OPENBOOT_XHCI_ERR_IO;
    struct openboot_xhci_trb *trb = ring + ring_index;
    uint32_t data_in = (request_type & 0x80) ? 1U : 0U;
    /* TRT: 0 = no Data Stage, 2 = OUT Data Stage, 3 = IN Data Stage. */
    uint32_t trt = length ? (data_in ? 3U : 2U) : 0U;
    trb[0].address = xhci_setup_immediate(xhci->control_setup);
    trb[0].status = 8;
    trb[0].control = (2U << 10) | (trt << 16) | XHCI_IDT | cycle;
    if (length) {
        trb[1].address = xhci->data_buffer_iova;
        trb[1].status = length;
        trb[1].control = (3U << 10) | (data_in << 16) | cycle;
    }
    trb[count - 1].address = 0;
    trb[count - 1].status = 0;
    uint32_t direction = (!length || !(request_type & 0x80)) ? (1U << 16) : 0;
    trb[count - 1].control = (4U << 10) | XHCI_IOC | direction | cycle;
    if (!length) {
        trb[2].address = 0;
        trb[2].status = 0;
        trb[2].control = (8U << 10) | cycle; /* owned No Op: no zero hole before the next TD */
    }
    xhci_ring_prepare(ring, ring_index, 3, cycle, xhci->ep0_ring_iova);

    xhci_sync_all(xhci);
    if (xhci->doorbell)
        xhci->doorbell[xhci->slot_id] = 1;
    if (xhci->notify)
        xhci->notify(xhci, 1);
    size_t actual = 0;
    int result = xhci_transfer_event(xhci,
                                     xhci->ep0_ring_iova + (uint64_t)(ring_index + count - 1) * 16,
                                     length ? xhci->ep0_ring_iova + (uint64_t)(ring_index + 1) * 16 : 0,
                                     1, length, &actual);
    if (result)
        return result;
    xhci_ring_advance(&xhci->ep0_index, &xhci->ep0_cycle, 3);
    if (actual != length)
        return OPENBOOT_XHCI_ERR_IO;
    if (length) {
        uint8_t *output = buffer;
        xhci_sync(xhci, xhci->data_buffer, length, 1);
        for (uint32_t i = 0; i < length; i++)
            output[i] = xhci->data_buffer[i];
    }
    return 0;
}

int openboot_xhci_get_configuration_descriptor(struct openboot_xhci *xhci, void *buffer,
                                               uint32_t length)
{
    return xhci_control_custom(xhci, 0x80, 6, 0x0200, 0, buffer, length);
}

int openboot_xhci_set_configuration(struct openboot_xhci *xhci, uint32_t configuration)
{
    if (!configuration || configuration > 0xff)
        return OPENBOOT_XHCI_ERR_ARGUMENT;
    return xhci_control_custom(xhci, 0, 9, configuration, 0, 0, 0);
}

static void xhci_bulk_context(struct openboot_xhci *xhci, uint32_t dci, uint32_t type,
                              uint32_t max_packet_size, uint64_t ring_iova)
{
    uint32_t *endpoint = (uint32_t *)(xhci->input_context + (dci + 1) * xhci->context_size);
    endpoint[1] = (max_packet_size << 16) | (type << 3) | (3U << 1);
    endpoint[2] = (uint32_t)(ring_iova | 1);
    endpoint[3] = (uint32_t)(ring_iova >> 32);
    endpoint[6] = 8192;
}

int openboot_xhci_configure_bulk(struct openboot_xhci *xhci, uint32_t out_dci, uint32_t in_dci,
                                 uint32_t max_packet_size)
{
    if (!xhci || !xhci->slot_id || out_dci < 2 || out_dci > 31 || in_dci < 2 || in_dci > 31 ||
        out_dci == in_dci || !max_packet_size)
        return OPENBOOT_XHCI_ERR_ARGUMENT;
    xhci_zero(xhci->input_context, sizeof(xhci->input_context));
    uint32_t *input = (uint32_t *)xhci->input_context;
    if (xhci->bulk_out_dci && xhci->bulk_out_dci != out_dci)
        input[0] |= 1U << xhci->bulk_out_dci;
    if (xhci->bulk_in_dci && xhci->bulk_in_dci != in_dci)
        input[0] |= 1U << xhci->bulk_in_dci;
    input[1] = 1U | (1U << out_dci) | (1U << in_dci);
    uint32_t *slot = (uint32_t *)(xhci->input_context + xhci->context_size);
    const uint32_t *output_slot = (const uint32_t *)xhci->device_context;
    for (uint32_t index = 0; index < xhci->context_size / 4; index++)
        slot[index] = output_slot[index];
    uint32_t entries = out_dci > in_dci ? out_dci : in_dci;
    slot[0] = (slot[0] & ~(0x1fU << 27)) | (entries << 27);
    xhci_bulk_context(xhci, out_dci, 2, max_packet_size, xhci->bulk_out_ring_iova);
    xhci_bulk_context(xhci, in_dci, 6, max_packet_size, xhci->bulk_in_ring_iova);
    int result = xhci_command(xhci, 12, xhci->input_context_iova, xhci->slot_id, 0, 0);
    if (!result) {
        xhci_reset_transfer_ring((struct openboot_xhci_trb *)xhci->bulk_out_ring,
                                 &xhci->bulk_out_index, &xhci->bulk_out_cycle,
                                 xhci->bulk_out_ring_iova);
        xhci_reset_transfer_ring((struct openboot_xhci_trb *)xhci->bulk_in_ring,
                                 &xhci->bulk_in_index, &xhci->bulk_in_cycle,
                                 xhci->bulk_in_ring_iova);
        xhci_sync(xhci, xhci->bulk_out_ring, sizeof(xhci->bulk_out_ring), 0); /* the zeroed rings: the transfers clean TRBs only */
        xhci_sync(xhci, xhci->bulk_in_ring, sizeof(xhci->bulk_in_ring), 0);
        xhci->bulk_out_dci = out_dci;
        xhci->bulk_in_dci = in_dci;
    }
    return result;
}

static int openboot_xhci_bulk(struct openboot_xhci *xhci, uint32_t dci, void *buffer, size_t size,
                              size_t *actual, int write)
{
    if (!xhci || !xhci->slot_id || !buffer || !actual || !size || size > sizeof(xhci->data_buffer))
        return OPENBOOT_XHCI_ERR_ARGUMENT;
    dci = write ? xhci->bulk_out_dci : xhci->bulk_in_dci;
    if (dci < 2 || dci > 31)
        return OPENBOOT_XHCI_ERR_ARGUMENT;
    struct openboot_xhci_trb *ring = write ? (void *)xhci->bulk_out_ring : (void *)xhci->bulk_in_ring;
    if (write) {
        const uint8_t *input = buffer;
        for (size_t index = 0; index < size; index++)
            xhci->data_buffer[index] = input[index];
    }
    uint32_t index = write ? xhci->bulk_out_index : xhci->bulk_in_index;
    uint32_t cycle = write ? xhci->bulk_out_cycle : xhci->bulk_in_cycle;
    if (!xhci_ring_can_enqueue(index, 1))
        return OPENBOOT_XHCI_ERR_IO;
    ring[index].status = size;
    ring[index].control = (1U << 10) | XHCI_IOC | cycle;
    ring[index].address = xhci->data_buffer_iova;
    uint64_t ring_iova = write ? xhci->bulk_out_ring_iova : xhci->bulk_in_ring_iova;
    xhci_ring_prepare(ring, index, 1, cycle, ring_iova);

    /* only what this transfer uses: the TRB, the data the controller reads (OUT) or will write (IN: no stale or dirty line of it may be
     * left to be evicted over the data) */
    xhci_sync_ring(xhci, ring, index, 1);
    xhci_sync(xhci, xhci->data_buffer, size, write ? 0 : 1);
    if (xhci->doorbell)
        xhci->doorbell[xhci->slot_id] = dci;
    if (xhci->notify)
        xhci->notify(xhci, dci);
    int result = xhci_transfer_event(xhci, ring_iova + (uint64_t)index * 16, 0, dci, size, actual);
    if (result)
        return result;
    if (write)
        xhci_ring_advance(&xhci->bulk_out_index, &xhci->bulk_out_cycle, 1);
    else
        xhci_ring_advance(&xhci->bulk_in_index, &xhci->bulk_in_cycle, 1);
    if (!write) {
        uint8_t *output = buffer;
        xhci_sync(xhci, xhci->data_buffer, *actual, 1); /* the DMA is done: no line read ahead during it may be used */
        for (size_t index = 0; index < *actual; index++)
            output[index] = xhci->data_buffer[index];
    }
    return 0;
}

OPENBOOT_BTI int openboot_xhci_bulk_read(void *context, void *buffer, size_t size, size_t *actual)
{
    return openboot_xhci_bulk(context, 3, buffer, size, actual, 0);
}

OPENBOOT_BTI int openboot_xhci_bulk_write(void *context, const void *buffer, size_t size, size_t *actual)
{
    return openboot_xhci_bulk(context, 2, (void *)buffer, size, actual, 1);
}

#endif
