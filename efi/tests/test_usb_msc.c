// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include "openboot_usb_msc.h"

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

struct fake_device {
    uint32_t tag;
    uint32_t lba;
    uint16_t blocks;
    int command;
    int fail_csw;
    uint32_t data_residue;
    uint32_t inquiry_actual;
    uint32_t block_actual;
    uint32_t csw_count;
};

static void put_le32(uint8_t *p, uint32_t value)
{
    p[0] = value;
    p[1] = value >> 8;
    p[2] = value >> 16;
    p[3] = value >> 24;
}

static uint32_t get_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static int fake_write(void *context, const void *buffer, size_t size, size_t *actual)
{
    struct fake_device *device = context;
    assert(size == 31);
    const uint8_t *cbw = buffer;
    device->data_residue = 0;
    assert(cbw[0] == 'U' && cbw[1] == 'S' && cbw[2] == 'B' && cbw[3] == 'C');
    device->tag = cbw[4] | ((uint32_t)cbw[5] << 8) | ((uint32_t)cbw[6] << 16) |
                  ((uint32_t)cbw[7] << 24);
    if (cbw[15] == 0x28) {
        device->lba = get_be32(cbw + 17);
        device->blocks = (cbw[22] << 8) | cbw[23];
        uint32_t expected = (uint32_t)device->blocks * 512;
        uint32_t transfer = cbw[8] | ((uint32_t)cbw[9] << 8) | ((uint32_t)cbw[10] << 16) |
                            ((uint32_t)cbw[11] << 24);
        assert(transfer == expected);
    }
    *actual = size;
    return 0;
}

static int fake_read(void *context, void *buffer, size_t size, size_t *actual)
{
    struct fake_device *device = context;
    if (size == 13) {
        uint8_t *csw = buffer;
        device->csw_count++;
        memset(csw, 0, size);
        memcpy(csw, "USBS", 4);
        put_le32(csw + 4, device->tag);
        put_le32(csw + 8, device->data_residue);
        csw[12] = device->fail_csw;
        *actual = size;
        return 0;
    }
    if (size == 36) {
        size_t transferred = device->inquiry_actual ? device->inquiry_actual : size;
        memset(buffer, 0, size);
        ((uint8_t *)buffer)[0] = 0x0e;
        device->data_residue = size - transferred;
        *actual = transferred;
        return 0;
    }
    if (size == 8) {
        uint8_t *capacity = buffer;
        capacity[0] = capacity[1] = capacity[2] = 0;
        capacity[3] = 0xff;
        capacity[4] = capacity[5] = 0;
        capacity[6] = 2;
        capacity[7] = 0;
        *actual = size;
        return 0;
    }

    assert(size == (size_t)device->blocks * 512);
    size_t transferred = device->block_actual ? device->block_actual : size;
    device->block_actual = 0;
    for (size_t byte = 0; byte < transferred; byte++)
        ((uint8_t *)buffer)[byte] =
            (uint8_t)(device->lba + byte / 512 + (byte % 512) * 37);
    device->data_residue = size - transferred;
    *actual = transferred;
    return 0;
}

int main(void)
{
    struct fake_device device = {0};
    device.inquiry_actual = 8; /* legal short INQUIRY must still drain and validate its CSW */
    struct openboot_usb_msc msc;
    assert(openboot_usb_msc_init(&msc, &device, fake_read, fake_write) == 0);
    assert(msc.block_size == 512 && msc.last_lba == 255);
    uint8_t data[1024] = {0};
    assert(msc.read_blocks(&msc, 3, 2, data) == 0);
    for (size_t block = 0; block < 2; block++) {
        for (size_t byte = 0; byte < 512; byte++)
            assert(data[block * 512 + byte] == (uint8_t)(3 + block + byte * 37));
    }
    assert(openboot_usb_msc_read_bytes(&msc, 3 * 512, data, 1024) == 0);
    assert(openboot_usb_msc_read_bytes(&msc, 1, data, 512) != 0);
    assert(msc.read_blocks(&msc, 255, 2, &(uint8_t[1024]){0}) != 0);
    device.block_actual = 256;
    uint32_t csw_before = device.csw_count;
    assert(msc.read_blocks(&msc, 0, 1, &(uint8_t[512]){0}) != 0);
    assert(device.csw_count == csw_before + 1); /* full-data error happens after CSW drain */
    assert(msc.read_blocks(&msc, 0, 1, &(uint8_t[512]){0}) == 0);
    device.fail_csw = 1;
    assert(msc.read_blocks(&msc, 0, 1, &(uint8_t[512]){0}) != 0);
    puts("USB MSC BOT/SCSI tests OK");
    return 0;
}
