// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include "openboot_xhci.h"

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static uint32_t fake_residual;
static int fake_bad_event;
static int fake_async_event;
static int fake_check_sync;
static uint32_t fake_control_short;
static int fake_control_two_events;
static uint32_t fake_config_out_dci = 2;
static uint32_t fake_config_in_dci = 3;
static uint32_t fake_out_index;
static uint32_t fake_in_index;
static uint32_t fake_out_dcs = 1;
static uint32_t fake_in_dcs = 1;

/* The cache maintenance the driver asks for: [address, address + length), clean (0) or clean and invalidate (1). */
static struct {
    const void *address;
    size_t length;
    int invalidate;
} sync_log[64];
static unsigned sync_count;
static unsigned doorbell_mark; /* sync_count when the controller was rung: calls before it are the clean before DMA, after it the invalidate after */
extern uint64_t openboot_xhci_host_ticks, openboot_xhci_host_step;

static void fake_sync(struct openboot_xhci *xhci, const void *address, size_t length, int invalidate)
{
    (void)xhci;
    sync_log[sync_count % 64].address = address;
    sync_log[sync_count % 64].length = length;
    sync_log[sync_count % 64].invalidate = invalidate;
    sync_count++;
}

static int synced(const void *address, size_t length, int invalidate)
{
    for (unsigned i = 0; i < sync_count && i < 64; i++)
        if (sync_log[i].invalidate >= invalidate && (const char *)sync_log[i].address <= (const char *)address &&
            (const char *)address + length <= (const char *)sync_log[i].address + sync_log[i].length)
            return 1;
    return 0;
}

static uint64_t fake_map(void *context, void *address)
{
    (void)context;
    return (uint64_t)address;
}

static void fake_read_dequeue(struct openboot_xhci *xhci, uint32_t dci, int write)
{
    uint32_t *endpoint = (void *)(xhci->input_context + (dci + 1) * xhci->context_size);
    uint64_t dequeue = (uint64_t)endpoint[2] | ((uint64_t)endpoint[3] << 32);
    uint64_t ring_iova = write ? xhci->bulk_out_ring_iova : xhci->bulk_in_ring_iova;
    uint32_t index = (dequeue & ~0xfULL) - ring_iova;
    assert(index % 16 == 0 && index / 16 < 255);
    if (write) {
        fake_out_index = index / 16;
        fake_out_dcs = dequeue & 1;
    } else {
        fake_in_index = index / 16;
        fake_in_dcs = dequeue & 1;
    }
}

static void fake_doorbell(struct openboot_xhci *xhci, uint32_t target)
{
    doorbell_mark = sync_count;
    if (fake_async_event) {
        uint32_t event = xhci->event_index;
        xhci->event_ring[event].address = 0x1234;
        xhci->event_ring[event].status = 0;
        xhci->event_ring[event].control = (34U << 10) | xhci->event_cycle;
    }
    if (target == 1) {
        static const uint8_t descriptor[18] = {
            0x12, 0x01, 0x00, 0x02, 0x00, 0x00, 0x00, 0x40,
            0x09, 0x12, 0x34, 0x56, 0x00, 0x01, 0x01, 0x02, 0x00, 0x01,
        };
        for (uint32_t i = 0; i < sizeof(descriptor); i++)
            xhci->data_buffer[i] = descriptor[i];
        uint32_t event = (xhci->event_index + (fake_async_event ? 1 : 0)) & 0xff;
        uint32_t length = xhci->control_setup[6] | ((uint32_t)xhci->control_setup[7] << 8);
        uint32_t count = length ? 3 : 2;
        /* Setup Stage TRB: setup packet inline (IDT), no chain, TRT per request. */
        struct openboot_xhci_trb *ep0 = (void *)xhci->ep0_ring;
        struct openboot_xhci_trb *setup = &ep0[xhci->ep0_index];
        uint64_t immediate = 0;
        for (uint32_t i = 0; i < 8; i++)
            immediate |= (uint64_t)xhci->control_setup[i] << (8 * i);
        assert(setup->address == immediate);
        assert(setup->status == 8);
        assert(xhci->control_setup[1] == 6 || xhci->control_setup[1] == 9);
        assert(((setup->control >> 10) & 0x3f) == 2);
        assert((setup->control & 0x40) && !(setup->control & 0x10));
        uint32_t trt = (setup->control >> 16) & 3;
        assert(trt == (length ? ((xhci->control_setup[0] & 0x80) ? 3U : 2U) : 0U));
        if (length) {
            struct openboot_xhci_trb *data = &ep0[xhci->ep0_index + 1];
            assert(((data->control >> 10) & 0x3f) == 3 && !(data->control & 0x10));
            assert(((data->control >> 16) & 1) == ((xhci->control_setup[0] & 0x80) ? 1U : 0U));
        }
        if (fake_control_two_events && length) {
            xhci->event_ring[event].address = xhci->ep0_ring_iova +
                                               ((uint64_t)xhci->ep0_index + 1) * 16;
            xhci->event_ring[event].status = (13U << 24) | fake_control_short;
            xhci->event_ring[event].control = (32U << 10) | (xhci->slot_id << 24) |
                                               (1U << 16) | xhci->event_cycle;
            event = (event + 1) & 0xff;
        }
        xhci->event_ring[event].address = xhci->ep0_ring_iova +
                                           ((uint64_t)xhci->ep0_index + count - 1) * 16;
        xhci->event_ring[event].status = 1U << 24;
        xhci->event_ring[event].control = (32U << 10) | (xhci->slot_id << 24) | (1U << 16) |
                                           xhci->event_cycle;
        return;
    }
    if (target >= 2 && (target == xhci->bulk_in_dci || target == xhci->bulk_out_dci)) {
        int write = target == xhci->bulk_out_dci;
        uint32_t index = write ? fake_out_index : fake_in_index;
        uint32_t cycle = write ? fake_out_dcs : fake_in_dcs;
        struct openboot_xhci_trb *ring = write ? (void *)xhci->bulk_out_ring : (void *)xhci->bulk_in_ring;
        uint64_t ring_iova = write ? xhci->bulk_out_ring_iova : xhci->bulk_in_ring_iova;
        assert(ring[index].address == xhci->data_buffer_iova);
        if (fake_check_sync) {
            /* what the controller reads (the TRB, the Link TRB, the OUT data) is clean in memory, what it writes (the IN data)
             * is not in the cache */
            assert(synced(&ring[index], sizeof(ring[index]), 0));
            if (index == 254)
                assert(synced(&ring[255], sizeof(ring[255]), 0));
            assert(synced(xhci->data_buffer, ring[index].status, write ? 0 : 1));
        }
        assert(((ring[index].control >> 10) & 0x3f) == 1);
        assert((ring[index].control & 1) == cycle);
        if (!write) {
            static const uint8_t response[4] = {4, 3, 2, 1};
            for (uint32_t i = 0; i < sizeof(response); i++)
                xhci->data_buffer[i] = response[i];
        }
        uint32_t event = (xhci->event_index + (fake_async_event ? 1 : 0)) & 0xff;
        xhci->event_ring[event].address = (ring_iova + (uint64_t)index * 16) ^ fake_bad_event;
        xhci->event_ring[event].status = (1U << 24) | fake_residual;
        xhci->event_ring[event].control = (32U << 10) | (xhci->slot_id << 24) | (target << 16) |
                                           xhci->event_cycle;
        if (index == 254) {
            index = 0;
            cycle ^= 1;
        } else {
            index++;
        }
        if (write) {
            fake_out_index = index;
            fake_out_dcs = cycle;
        } else {
            fake_in_index = index;
            fake_in_dcs = cycle;
        }
        return;
    }

    assert(target == 0);
    uint32_t index = xhci->command_index;
    uint32_t type = (xhci->command_ring[index].control >> 10) & 0x3f;
    if (type == 12) {
        fake_read_dequeue(xhci, fake_config_out_dci, 1);
        fake_read_dequeue(xhci, fake_config_in_dci, 0);
    }
    if (type == 11 || type == 12) {
        memcpy(xhci->device_context, xhci->input_context + xhci->context_size,
               xhci->context_size);
    }
    uint32_t event = (xhci->event_index + (fake_async_event ? 1 : 0)) & 0xff;
    xhci->event_ring[event].address = xhci->command_ring_iova + index * 16;
    xhci->event_ring[event].status = 1U << 24;
    if (type == 9)
        xhci->event_ring[event].control = (33U << 10) | (1U << 24) | xhci->event_cycle;
    else
        xhci->event_ring[event].control = (33U << 10) | (xhci->slot_id << 24) |
                                           xhci->event_cycle;
}

static void fake_reset(struct openboot_xhci *xhci)
{
    volatile uint32_t *op = xhci->operational;
    op[0] = 0;
    op[1] = 0;
}

int main(void)
{
    uint32_t registers[2048];
    memset(registers, 0, sizeof(registers));
    registers[0] = 0x20;
    registers[0x04 / 4] = 1;
    registers[0x14 / 4] = 0x400;
    registers[0x18 / 4] = 0x200;
    registers[0x1c / 4] = 1U << 2;
    registers[0x24 / 4] = 1; /* HCHalted, the operational registers start at 0x20 */
    struct openboot_xhci xhci;
    memset(&xhci, 0, sizeof(xhci));
    xhci.mmio = registers;
    xhci.map = fake_map;
    xhci.notify = fake_doorbell;
    xhci.reset = fake_reset;
    xhci.sync = fake_sync;

    int init_result = openboot_xhci_init(&xhci);
    fprintf(stderr, "xHCI init result=%d\n", init_result);
    assert(init_result == 0);
    assert(xhci.command_ring_iova != 0 && xhci.device_context_iova != 0);
    assert(xhci.dcbaap[0] == 0);
    assert(xhci.runtime[10] == 1 && xhci.runtime[14] == (uint32_t)xhci.event_ring_iova);
    assert(xhci.runtime[12] != 0);
    assert(xhci.slot_id == 0);
    assert(openboot_xhci_enable_slot(&xhci) == 0);
    assert(xhci.slot_id == 1);
    assert(xhci.runtime[14] == (uint32_t)(xhci.event_ring_iova + 16));
    assert(xhci.dcbaap[1] == xhci.device_context_iova);
    assert(openboot_xhci_address_device(&xhci, 3, 64, 0) == 0);

    uint32_t *input = (void *)xhci.input_context;
    assert(input[1] == 3);
    uint32_t *slot = (void *)(xhci.input_context + xhci.context_size);
    assert(((slot[0] >> 20) & 7) == 3);
    uint32_t *ep0 = (void *)(xhci.input_context + 2 * xhci.context_size);
    assert(((ep0[1] >> 3) & 7) == 4);
    assert((ep0[1] >> 16) == 64);

    uint8_t descriptor[18];
    assert(openboot_xhci_get_device_descriptor(&xhci, descriptor, sizeof(descriptor)) == 0);
    assert(descriptor[0] == 0x12 && descriptor[1] == 0x01 && descriptor[7] == 64);
    assert(descriptor[8] == 0x09 && descriptor[9] == 0x12);
    fake_control_short = 4;
    fake_control_two_events = 1;
    assert(openboot_xhci_get_device_descriptor(&xhci, descriptor, sizeof(descriptor)) != 0);
    fake_control_two_events = 0;
    fake_control_short = 0;
    assert(openboot_xhci_get_device_descriptor(&xhci, descriptor, sizeof(descriptor)) == 0);
    uint8_t configuration[9];
    int config_result = openboot_xhci_get_configuration_descriptor(&xhci, configuration,
                                                                    sizeof(configuration));
    fprintf(stderr, "xHCI get config result=%d\n", config_result);
    assert(config_result == 0);
    assert(openboot_xhci_set_configuration(&xhci, 1) == 0);
    uint32_t ep0_start = xhci.ep0_index;
    assert(openboot_xhci_set_configuration(&xhci, 1) == 0);
    struct openboot_xhci_trb *ep0_ring = (void *)xhci.ep0_ring;
    assert(((ep0_ring[ep0_start + 2].control >> 10) & 0x3f) == 8);
    assert(xhci.ep0_index == ep0_start + 3);
    assert(openboot_xhci_get_configuration_descriptor(&xhci, configuration,
                                                       sizeof(configuration)) == 0);

    int bulk_result = openboot_xhci_configure_bulk(&xhci, 2, 3, 512);
    fprintf(stderr, "xHCI configure bulk result=%d\n", bulk_result);
    assert(bulk_result == 0);
    assert(input[0] == 0);
    assert(input[1] == (1U | (1U << 2) | (1U << 3)));
    assert(((slot[0] >> 27) & 0x1f) == 3);
    assert(((slot[0] >> 20) & 7) == 3);
    assert((slot[1] >> 16) == 1);
    uint32_t *bulk_out = (void *)(xhci.input_context + 3 * xhci.context_size);
    uint32_t *bulk_in = (void *)(xhci.input_context + 4 * xhci.context_size);
    assert(((bulk_out[1] >> 3) & 7) == 2);
    assert(((bulk_in[1] >> 3) & 7) == 6);

    uint8_t out[4] = {1, 2, 3, 4};
    size_t actual = 0;
    for (int iteration = 0; iteration < 2; iteration++) {
        assert(openboot_xhci_bulk_write(&xhci, out, sizeof(out), &actual) == 0 &&
               actual == sizeof(out));
        uint8_t in[4] = {0};
        actual = 0;
        assert(openboot_xhci_bulk_read(&xhci, in, sizeof(in), &actual) == 0 &&
               actual == sizeof(in));
        assert(in[0] == 4 && in[1] == 3 && in[2] == 2 && in[3] == 1);
    }

    fake_config_out_dci = 4;
    fake_config_in_dci = 5;
    assert(openboot_xhci_configure_bulk(&xhci, 4, 5, 512) == 0);
    assert(input[0] == ((1U << 2) | (1U << 3)));
    assert(input[1] == (1U | (1U << 4) | (1U << 5)));
    assert(((slot[0] >> 27) & 0x1f) == 5);
    assert(xhci.bulk_out_index == 0 && xhci.bulk_out_cycle == 1);
    assert(xhci.bulk_in_index == 0 && xhci.bulk_in_cycle == 1);
    assert(openboot_xhci_bulk_write(&xhci, out, sizeof(out), &actual) == 0 && actual == sizeof(out));
    uint8_t in[4] = {0};
    assert(openboot_xhci_bulk_read(&xhci, in, sizeof(in), &actual) == 0 && actual == sizeof(in));

    fake_config_out_dci = 2;
    fake_config_in_dci = 3;
    assert(openboot_xhci_configure_bulk(&xhci, 2, 3, 512) == 0);
    assert(input[0] == ((1U << 4) | (1U << 5)));
    assert(((slot[0] >> 27) & 0x1f) == 3);
    assert(xhci.bulk_out_index == 0 && xhci.bulk_out_cycle == 1);
    assert(xhci.bulk_in_index == 0 && xhci.bulk_in_cycle == 1);
    assert(openboot_xhci_bulk_write(&xhci, out, sizeof(out), &actual) == 0 && actual == sizeof(out));
    assert(openboot_xhci_bulk_read(&xhci, in, sizeof(in), &actual) == 0 && actual == sizeof(in));

    fake_async_event = 1;
    assert(openboot_xhci_get_configuration_descriptor(&xhci, configuration,
                                                       sizeof(configuration)) == 0);
    assert(openboot_xhci_bulk_read(&xhci, in, sizeof(in), &actual) == 0 && actual == sizeof(in));
    fake_async_event = 0;

    xhci.command_index = 254;
    xhci.command_cycle = 1;
    assert(openboot_xhci_enable_slot(&xhci) == 0);
    assert(xhci.command_index == 0 && xhci.command_cycle == 0);
    assert(xhci.command_ring[255].address == xhci.command_ring_iova);
    assert((xhci.command_ring[255].control & 1) == 1);
    assert(openboot_xhci_enable_slot(&xhci) == 0);

    xhci.bulk_out_index = 254;
    xhci.bulk_out_cycle = 1;
    fake_out_index = 254;
    fake_out_dcs = 1;
    assert(openboot_xhci_bulk_write(&xhci, out, sizeof(out), &actual) == 0);
    assert(xhci.bulk_out_index == 0 && xhci.bulk_out_cycle == 0);
    assert(((struct openboot_xhci_trb *)xhci.bulk_out_ring)[254].address == xhci.data_buffer_iova);
    assert((((struct openboot_xhci_trb *)xhci.bulk_out_ring)[255].control & 1) == 1);
    xhci.bulk_in_index = 254;
    xhci.bulk_in_cycle = 1;
    fake_in_index = 254;
    fake_in_dcs = 1;
    assert(openboot_xhci_bulk_read(&xhci, in, sizeof(in), &actual) == 0);
    assert(xhci.bulk_in_index == 0 && xhci.bulk_in_cycle == 0);

    xhci.ep0_index = 252;
    xhci.ep0_cycle = 1;
    assert(openboot_xhci_get_device_descriptor(&xhci, descriptor, sizeof(descriptor)) == 0);
    assert(xhci.ep0_index == 0 && xhci.ep0_cycle == 0);
    assert(ep0_ring[255].address == xhci.ep0_ring_iova);
    assert((ep0_ring[255].control & 1) == 1);
    assert(openboot_xhci_set_configuration(&xhci, 1) == 0);
    assert(openboot_xhci_get_configuration_descriptor(&xhci, configuration,
                                                       sizeof(configuration)) == 0);

    /* one bulk transfer touches the ranges it uses: data, TRB, the event polled, never the whole controller */
    fake_check_sync = 1;
    sync_count = 0;
    assert(openboot_xhci_bulk_write(&xhci, out, sizeof(out), &actual) == 0 && actual == sizeof(out));
    assert(sync_count > 0);
    for (unsigned i = 0; i < sync_count; i++)
        assert(sync_log[i].length <= 64);
    assert(synced(&((struct openboot_xhci_trb *)xhci.event_ring)[(xhci.event_index + 255) & 0xff], 16, 1));
    sync_count = 0;
    assert(openboot_xhci_bulk_read(&xhci, in, sizeof(in), &actual) == 0 && actual == sizeof(in));
    for (unsigned i = 0; i < sync_count; i++)
        assert(sync_log[i].length <= 64);
    assert(synced(xhci.data_buffer, sizeof(in), 1)); /* the data the CPU is about to read */
    /* the invalidate that matters is the one after the controller wrote: an entry logged after the doorbell covers the data read */
    {
        int after = 0;
        for (unsigned i = doorbell_mark; i < sync_count && i < 64; i++)
            if (sync_log[i].invalidate && (const char *)sync_log[i].address <= (const char *)xhci.data_buffer &&
                (const char *)xhci.data_buffer + sizeof(in) <= (const char *)sync_log[i].address + sync_log[i].length)
                after = 1;
        assert(after);
    }
    /* a TD on the last TRB before the Link TRB cleans the Link TRB too */
    xhci.bulk_out_index = 254;
    xhci.bulk_out_cycle = 1;
    fake_out_index = 254;
    fake_out_dcs = 1;
    assert(openboot_xhci_bulk_write(&xhci, out, sizeof(out), &actual) == 0);
    fake_check_sync = 0;

    /* a transfer of the whole bounce is one TRB inside one 64 KiB range; one byte more is refused */
    assert(sizeof(xhci.data_buffer) == 0x10000 && (xhci.data_buffer_iova & 0xffff) == 0);
    static uint8_t big[0x10001];
    fake_check_sync = 1;
    sync_count = 0;
    assert(openboot_xhci_bulk_read(&xhci, big, 0x10000, &actual) == 0 && actual == 0x10000);
    {
        /* the 64 KiB read: the post-event invalidate covers the bytes that arrived, logged after the doorbell, from a clean log */
        int after = 0;
        for (unsigned i = doorbell_mark; i < sync_count && i < 64; i++)
            if (sync_log[i].invalidate && (const char *)sync_log[i].address <= (const char *)xhci.data_buffer &&
                (const char *)xhci.data_buffer + 0x10000 <= (const char *)sync_log[i].address + sync_log[i].length)
                after = 1;
        assert(after);
    }
    fake_residual = 0x8000;
    sync_count = 0;
    assert(openboot_xhci_bulk_read(&xhci, big, 0x10000, &actual) == 0 && actual == 0x8000);
    {
        int after = 0;
        for (unsigned i = doorbell_mark; i < sync_count && i < 64; i++)
            if (sync_log[i].invalidate && (const char *)sync_log[i].address <= (const char *)xhci.data_buffer &&
                (const char *)xhci.data_buffer + 0x8000 <= (const char *)sync_log[i].address + sync_log[i].length)
                after = 1;
        assert(after);
    }
    fake_residual = 0x10001;
    assert(openboot_xhci_bulk_read(&xhci, big, 0x10000, &actual) != 0); /* a residual above the request is an error */
    fake_residual = 0;
    fake_check_sync = 0;
    fake_in_index = xhci.bulk_in_index; /* the failed transfer left the ring where it was */
    fake_in_dcs = xhci.bulk_in_cycle;
    assert(openboot_xhci_bulk_read(&xhci, big, 0x10001, &actual) == OPENBOOT_XHCI_ERR_ARGUMENT);
    assert(openboot_xhci_bulk_write(&xhci, big, 0x10001, &actual) == OPENBOOT_XHCI_ERR_ARGUMENT);

    fake_residual = 1;
    in[3] = 0xa5;
    assert(openboot_xhci_bulk_read(&xhci, in, sizeof(in), &actual) == 0 && actual == 3);
    assert(in[0] == 4 && in[1] == 3 && in[2] == 2 && in[3] == 0xa5);
    fake_residual = 4;
    actual = 99;
    assert(openboot_xhci_bulk_read(&xhci, in, sizeof(in), &actual) == 0 && actual == 0);
    fake_residual = 0;
    /* a transfer with no matching event gives up on the clock, after 2 s, not after a count of spins: 0.1 s per clock read */
    fake_bad_event = 1;
    openboot_xhci_host_step = 100000;
    uint64_t t0 = openboot_xhci_host_ticks;
    assert(openboot_xhci_bulk_read(&xhci, in, sizeof(in), &actual) == OPENBOOT_XHCI_ERR_IO);
    assert(openboot_xhci_host_ticks - t0 >= 2000000 && openboot_xhci_host_ticks - t0 <= 2400000);
    fake_bad_event = 0;
    openboot_xhci_host_step = 1;

    memset(registers, 0, sizeof(registers));
    registers[0] = 0x20;
    registers[0x04 / 4] = 1;
    registers[0x08 / 4] = 1U << 21; /* Max Scratchpad Buffers Lo = 1 */
    registers[0x14 / 4] = 0x400;
    registers[0x18 / 4] = 0x200;
    registers[0x1c / 4] = 1U << 2;
    registers[0x24 / 4] = 1; /* HCHalted, the operational registers start at 0x20 */
    struct openboot_xhci scratch;
    memset(&scratch, 0, sizeof(scratch));
    scratch.mmio = registers;
    scratch.map = fake_map;
    scratch.reset = fake_reset;
    assert(openboot_xhci_init(&scratch) == 0);
    assert(scratch.dcbaap[0] != 0 && scratch.scratch_array[0] != 0);

    registers[0x08 / 4] = 1U << 27; /* Max Scratchpad Buffers Hi = 1 => 32, within policy */
    struct openboot_xhci scratch_hi;
    memset(&scratch_hi, 0, sizeof(scratch_hi));
    scratch_hi.mmio = registers;
    scratch_hi.map = fake_map;
    scratch_hi.reset = fake_reset;
    registers[0x24 / 4] = 1;
    assert(openboot_xhci_init(&scratch_hi) == 0);
    assert(scratch_hi.dcbaap[0] != 0 && scratch_hi.scratch_array[31] != 0);

    registers[0x08 / 4] = 4U << 27; /* Max Scratchpad Buffers Hi = 4 => 128, above policy */
    struct openboot_xhci scratch_over;
    memset(&scratch_over, 0, sizeof(scratch_over));
    scratch_over.mmio = registers;
    scratch_over.map = fake_map;
    scratch_over.reset = fake_reset;
    registers[0x24 / 4] = 1;
    assert(openboot_xhci_init(&scratch_over) == OPENBOOT_XHCI_ERR_UNSUPPORTED);

    puts("xHCI reset/enable-slot/address/descriptor/bulk tests OK");
    return 0;
}
