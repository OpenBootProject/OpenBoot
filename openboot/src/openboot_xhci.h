/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
#ifndef OPENBOOT_XHCI_H
#define OPENBOOT_XHCI_H

#include <stddef.h>
#include <stdint.h>

#define OPENBOOT_XHCI_ERR_IO (-1)
#define OPENBOOT_XHCI_ERR_FORMAT (-2)
#define OPENBOOT_XHCI_ERR_UNSUPPORTED (-4)
#define OPENBOOT_XHCI_ERR_ARGUMENT (-5)
#define OPENBOOT_XHCI_ERR_DEVICE (-6)

#define OPENBOOT_XHCI_MAX_SLOTS 127
#define OPENBOOT_XHCI_MAX_SCRATCHPADS 96

struct openboot_xhci_trb {
    uint64_t address;
    uint32_t status;
    uint32_t control;
};

struct openboot_xhci_erst_entry {
    uint64_t base;
    uint32_t size;
    uint32_t reserved;
};

typedef uint64_t (*openboot_xhci_map_fn)(void *context, void *address);
struct openboot_xhci;

typedef void (*openboot_xhci_notify_fn)(struct openboot_xhci *xhci, uint32_t target);
typedef void (*openboot_xhci_reset_fn)(struct openboot_xhci *xhci);
/* Cache maintenance of [address, address + length) inside the controller: invalidate 0 cleans it (the CPU wrote, the controller will read),
 * 1 cleans and invalidates it (the controller wrote or may write, the CPU will read). */
typedef void (*openboot_xhci_sync_fn)(struct openboot_xhci *xhci, const void *address, size_t length, int invalidate);

struct openboot_xhci {
    void *context;
    volatile uint32_t *mmio;
    volatile uint32_t *operational;
    volatile uint32_t *runtime;
    volatile uint32_t *doorbell;
    openboot_xhci_map_fn map;
    openboot_xhci_notify_fn notify;
    openboot_xhci_reset_fn reset;
    openboot_xhci_sync_fn sync;

    uint32_t context_size;
    uint32_t root_port;
    uint32_t slot_id;
    uint32_t bulk_out_dci;
    uint32_t bulk_in_dci;
    uint32_t command_index;
    uint32_t event_index;
    uint32_t command_cycle;
    uint32_t event_cycle;
    uint32_t ep0_index;
    uint32_t ep0_cycle;
    uint32_t bulk_out_index;
    uint32_t bulk_out_cycle;
    uint32_t bulk_in_index;
    uint32_t bulk_in_cycle;

    uint64_t completion_address;
    uint32_t completion_status;
    uint32_t completion_control;
    uint32_t completion_operation;
    uint64_t transfer_address;
    uint32_t transfer_status;
    uint32_t transfer_control;

    uint64_t dcbaap[OPENBOOT_XHCI_MAX_SLOTS + 1] __attribute__((aligned(64)));
    uint64_t scratch_array[OPENBOOT_XHCI_MAX_SCRATCHPADS] __attribute__((aligned(64)));
    struct openboot_xhci_trb command_ring[256] __attribute__((aligned(0x4000)));
    struct openboot_xhci_trb event_ring[256] __attribute__((aligned(0x4000)));
    struct openboot_xhci_erst_entry erst[1];
    uint64_t command_ring_iova;
    uint64_t event_ring_iova;
    uint64_t device_context_iova;
    uint64_t input_context_iova;
    uint64_t ep0_ring_iova;
    uint64_t bulk_out_ring_iova;
    uint64_t bulk_in_ring_iova;
    uint64_t data_buffer_iova;
    uint64_t control_setup_iova;
    uint8_t device_context[4096] __attribute__((aligned(0x4000)));
    uint8_t input_context[4096] __attribute__((aligned(0x4000)));
    uint8_t ep0_ring[4096] __attribute__((aligned(0x4000)));
    uint8_t bulk_out_ring[4096] __attribute__((aligned(0x4000)));
    uint8_t bulk_in_ring[4096] __attribute__((aligned(0x4000)));
    /* The bounce of every transfer: one TRB takes at most 64 KiB and must not cross a 64 KiB boundary, so one aligned 64 KiB block. */
    uint8_t data_buffer[0x10000] __attribute__((aligned(0x10000)));
    uint8_t control_setup[8] __attribute__((aligned(64)));
    uint8_t scratchpad[OPENBOOT_XHCI_MAX_SCRATCHPADS][0x4000] __attribute__((aligned(0x4000)));
};

int openboot_xhci_init(struct openboot_xhci *xhci) __attribute__((visibility("hidden")));
int openboot_xhci_enable_slot(struct openboot_xhci *xhci) __attribute__((visibility("hidden")));
int openboot_xhci_address_device(struct openboot_xhci *xhci, uint32_t speed,
                                 uint32_t max_packet_size, uint32_t bsr) __attribute__((visibility("hidden")));
int openboot_xhci_get_device_descriptor(struct openboot_xhci *xhci, void *buffer,
                                        uint32_t length) __attribute__((visibility("hidden")));
int openboot_xhci_get_configuration_descriptor(struct openboot_xhci *xhci, void *buffer,
                                               uint32_t length)
    __attribute__((visibility("hidden")));
int openboot_xhci_set_configuration(struct openboot_xhci *xhci, uint32_t configuration)
    __attribute__((visibility("hidden")));
int openboot_xhci_configure_bulk(struct openboot_xhci *xhci, uint32_t out_dci, uint32_t in_dci,
                                 uint32_t max_packet_size) __attribute__((visibility("hidden")));
int openboot_xhci_bulk_read(void *context, void *buffer, size_t size, size_t *actual)
    __attribute__((visibility("hidden")));
int openboot_xhci_bulk_write(void *context, const void *buffer, size_t size, size_t *actual)
    __attribute__((visibility("hidden")));

#endif
