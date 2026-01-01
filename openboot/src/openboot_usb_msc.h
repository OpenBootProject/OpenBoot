/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
#ifndef OPENBOOT_USB_MSC_H
#define OPENBOOT_USB_MSC_H

#include <stddef.h>
#include <stdint.h>

#define OPENBOOT_USB_MSC_ERR_IO (-1)
#define OPENBOOT_USB_MSC_ERR_FORMAT (-2)
#define OPENBOOT_USB_MSC_ERR_ARGUMENT (-5)
#define OPENBOOT_USB_MSC_ERR_DEVICE (-6)

typedef int (*openboot_usb_bulk_read_fn)(void *context, void *buffer, size_t size,
                                         size_t *actual);
typedef int (*openboot_usb_bulk_write_fn)(void *context, const void *buffer, size_t size,
                                          size_t *actual);

struct openboot_usb_msc {
    void *context;
    openboot_usb_bulk_read_fn bulk_read;
    openboot_usb_bulk_write_fn bulk_write;
    uint32_t tag;
    uint32_t block_size;
    uint32_t last_lba;
    uint8_t last_cdb;
    uint8_t last_csw[13];
    int (*read_blocks)(struct openboot_usb_msc *msc, uint32_t lba, uint16_t blocks,
                       void *buffer);
};

int openboot_usb_msc_init(struct openboot_usb_msc *msc, void *context,
                          openboot_usb_bulk_read_fn bulk_read,
                          openboot_usb_bulk_write_fn bulk_write)
    __attribute__((visibility("hidden")));
int openboot_usb_msc_read_bytes(void *context, uint64_t offset, void *buffer, size_t size)
    __attribute__((visibility("hidden")));

#endif
