/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

/* USB Mass Storage Bulk-Only Transport + small SCSI read-only subset. */

#ifdef RAW_USB_HOST

#include "openboot_usb_msc.h"

#ifndef OPENBOOT_HOST_TEST
#include "utils.h"
#define MSC_DELAY(ms) mdelay(ms)
#else
#define MSC_DELAY(ms) ((void)0)
#endif

#ifndef OPENBOOT_HOST_TEST
#pragma clang section text=".boot_exec.openboot_usb_msc"
#define OPENBOOT_BTI __attribute__((target("branch-protection=bti"), noinline))
#else
#define OPENBOOT_BTI
#endif

static void msc_le32(uint8_t *p, uint32_t value)
{
    p[0] = value;
    p[1] = value >> 8;
    p[2] = value >> 16;
    p[3] = value >> 24;
}

static uint32_t msc_get_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static void msc_be16(uint8_t *p, uint16_t value)
{
    p[0] = value >> 8;
    p[1] = value;
}

static void msc_be32(uint8_t *p, uint32_t value)
{
    p[0] = value >> 24;
    p[1] = value >> 16;
    p[2] = value >> 8;
    p[3] = value;
}

static uint32_t msc_get_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static int msc_transfer(struct openboot_usb_msc *msc, const uint8_t *cdb, uint8_t cdb_size,
                        void *data, uint32_t data_size, int allow_short)
{
    uint8_t cbw[31] = {0};
    msc->last_cdb = cdb[0];
    for (uint8_t index = 0; index < sizeof(msc->last_csw); index++)
        msc->last_csw[index] = 0;
    msc_le32(cbw, 0x43425355);
    msc_le32(cbw + 4, msc->tag++);
    msc_le32(cbw + 8, data_size);
    cbw[12] = data_size ? 0x80 : 0;
    cbw[13] = 0;
    cbw[14] = cdb_size;
    for (uint8_t index = 0; index < cdb_size && index < 16; index++)
        cbw[15 + index] = cdb[index];

    size_t actual = 0;
    if (msc->bulk_write(msc->context, cbw, sizeof(cbw), &actual) || actual != sizeof(cbw))
        return OPENBOOT_USB_MSC_ERR_IO;
    uint32_t data_actual = 0;
    if (data_size) {
        actual = 0;
        if (msc->bulk_read(msc->context, data, data_size, &actual) || actual > data_size)
            return OPENBOOT_USB_MSC_ERR_IO;
        data_actual = actual;
    }

    uint8_t csw[13];
    actual = 0;
    if (msc->bulk_read(msc->context, csw, sizeof(csw), &actual) || actual != sizeof(csw))
        return OPENBOOT_USB_MSC_ERR_IO;
    for (uint8_t index = 0; index < sizeof(csw); index++)
        msc->last_csw[index] = csw[index];
    if (msc_get_le32(csw) != 0x53425355 || msc_get_le32(csw + 4) != msc->tag - 1 ||
        msc_get_le32(csw + 8) != data_size - data_actual)
        return OPENBOOT_USB_MSC_ERR_FORMAT;
    if (csw[12])
        return OPENBOOT_USB_MSC_ERR_DEVICE;
    if (!allow_short && data_actual != data_size)
        return OPENBOOT_USB_MSC_ERR_FORMAT;
    return 0;
}

OPENBOOT_BTI static int openboot_usb_msc_read_blocks(struct openboot_usb_msc *msc, uint32_t lba,
                                                      uint16_t blocks, void *buffer)
{
    if (!msc || !buffer || !blocks || !msc->block_size || lba > msc->last_lba ||
        blocks - 1 > msc->last_lba - lba)
        return OPENBOOT_USB_MSC_ERR_ARGUMENT;
    uint64_t bytes = (uint64_t)blocks * msc->block_size;
    if (bytes > 0xffffffffULL)
        return OPENBOOT_USB_MSC_ERR_ARGUMENT;
    uint8_t cdb[10] = {0x28, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    msc_be32(cdb + 2, lba);
    msc_be16(cdb + 7, blocks);
    return msc_transfer(msc, cdb, sizeof(cdb), buffer, (uint32_t)bytes, 0);
}

OPENBOOT_BTI __attribute__((disable_tail_calls))
int openboot_usb_msc_read_bytes(void *context, uint64_t offset, void *buffer, size_t size)
{
    struct openboot_usb_msc *msc = context;
    if (!msc || !msc->block_size || offset % msc->block_size || size % msc->block_size)
        return OPENBOOT_USB_MSC_ERR_ARGUMENT;
    uint64_t lba = offset / msc->block_size;
    uint64_t blocks = size / msc->block_size;
    if (lba > 0xffffffffULL || !blocks || blocks > 0xffff)
        return OPENBOOT_USB_MSC_ERR_ARGUMENT;
    return msc->read_blocks(msc, (uint32_t)lba, (uint16_t)blocks, buffer);
}

int openboot_usb_msc_init(struct openboot_usb_msc *msc, void *context,
                          openboot_usb_bulk_read_fn bulk_read,
                          openboot_usb_bulk_write_fn bulk_write)
{
    if (!msc || !context || !bulk_read || !bulk_write)
        return OPENBOOT_USB_MSC_ERR_ARGUMENT;
    msc->context = context;
    msc->bulk_read = bulk_read;
    msc->bulk_write = bulk_write;
    msc->tag = 1;
    msc->block_size = 0;
    msc->last_lba = 0;
    msc->read_blocks = openboot_usb_msc_read_blocks;

    uint8_t inquiry[36];
    uint8_t cdb_inquiry[6] = {0x12, 0, 0, 0, sizeof(inquiry), 0};
    int result = msc_transfer(msc, cdb_inquiry, sizeof(cdb_inquiry), inquiry, sizeof(inquiry), 1);
    if (result)
        return result;

    uint8_t cdb_ready[6] = {0};
    for (uint32_t attempt = 0; attempt < 4; attempt++) {
        result = msc_transfer(msc, cdb_ready, sizeof(cdb_ready), 0, 0, 0);
        if (!result)
            break;
        MSC_DELAY(200);
    }
    if (result)
        return result;

    uint8_t capacity[8];
    uint8_t cdb_capacity[10] = {0x25, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    result = msc_transfer(msc, cdb_capacity, sizeof(cdb_capacity), capacity, sizeof(capacity), 0);
    if (result)
        return result;
    msc->last_lba = msc_get_be32(capacity);
    msc->block_size = msc_get_be32(capacity + 4);
    if (msc->block_size != 512 && msc->block_size != 1024 && msc->block_size != 2048 &&
        msc->block_size != 4096)
        return OPENBOOT_USB_MSC_ERR_FORMAT;
    return 0;
}

#endif
