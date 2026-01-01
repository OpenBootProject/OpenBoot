/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

#include "dbg/dbg_desc.h"
#include "dbg/dbg_config.h" /* OBLINK comes from build/dbg_cfg.h: without this the OBLink descriptors below were never compiled and the debug core presented 05ac:1881 in OBLink images */

#define DESC_DEVICE 1
#define DESC_CONFIG 2
#define DESC_STRING 3
#define DESC_QUALIFIER 6

const u8 dbg_desc_device[18] = {
    0x12, 0x01, /* bLength, bDescriptorType */
    0x00, 0x02, /* bcdUSB 0x0200 */
    0xff, 0xff, 0xff, /* class, subclass, protocol */
    0x40, /* bMaxPacketSize0 */
    0xac, 0x05, /* idVendor 0x05ac */
    0x81, 0x18, /* idProduct 0x1881 */
    0x00, 0x04, /* bcdDevice 0x0400 */
    0x01, 0x02, 0x00, /* iManufacturer, iProduct, iSerialNumber */
    0x01, /* bNumConfigurations */
};

const u8 dbg_desc_config[39] = {
    0x09, 0x02, 0x27, 0x00, /* bLength, type, wTotalLength 39 */
    0x01, 0x01, 0x00, /* bNumInterfaces, bConfigurationValue, iConfiguration: DC-8, K5 */
    0xc0, 0x00, /* bmAttributes, bMaxPower: DC-8, K5 */
    /* interface 0 alt 0, class ff, subclass fe */
    0x09, 0x04, 0x00, 0x00, 0x03, /* bLength, type, bInterfaceNumber, bAlternateSetting, bNumEndpoints */
    0xff, 0xfe, 0x00, /* class, subclass; bInterfaceProtocol 0: DC-8, K5 */
    0x00, /* iInterface: DC-8, K5 */
    /* bulk OUT 0x01, 512 bytes: address, order, attributes, size, interval DC-8, K5 */
    0x07, 0x05, 0x01, 0x02, 0x00, 0x02, 0x00,
    /* bulk IN 0x81, 512 bytes: replies, DC-8, K5 */
    0x07, 0x05, 0x81, 0x02, 0x00, 0x02, 0x00,
    /* bulk IN 0x82, 512 bytes, interval 0: the push endpoint, K32 answered by observation (hardware
     * gate M1.2a: the host arms a read on endpoint 130) */
    0x07, 0x05, 0x82, 0x02, 0x00, 0x02, 0x00,
};

/* The capture has no qualifier: it repeats the device descriptor's class and maxpacket, DC-8, K5. */
static const u8 qualifier[10] __attribute__((unused)) = {0x0a, 0x06, 0x00, 0x02, 0xff, 0xff, 0xff, 0x40, 0x01, 0x00};

static const u8 str_langid[4] = {0x04, 0x03, 0x09, 0x04}; /* 0x0409 */
static const u8 str_vendor[22] __attribute__((unused)) = {0x16, 0x03, 'A', 0, 'p', 0, 'p', 0, 'l', 0, 'e', 0,
                                  ' ',  0,    'I', 0, 'n', 0, 'c', 0, '.', 0};
static const u8 str_product[20] __attribute__((unused)) = {0x14, 0x03, 'D', 0, 'e', 0, 'b', 0, 'u', 0, 'g', 0,
                                   ' ',  0,    'U', 0, 'S', 0, 'B', 0};

/* OBLink (OBLINK=1 images): a plain CDC-ACM device, 1209:316d, the descriptors of the m1n1 gadget (usb_dwc3.c) for the debug core's bulk pair:
 * interface 0 = communications (ACM, notification IN 0x82, never used), interface 1 = data (bulk OUT 0x01, bulk IN 0x81). */
static const u8 oblink_device[18] = {
    0x12, 0x01, 0x00, 0x02, 0x02, 0x00, 0x00, 0x40, /* USB 2.00, class CDC, maxpacket0 64 */
    0x09, 0x12, 0x6d, 0x31, /* idVendor 0x1209, idProduct 0x316d */
    0x00, 0x01, 0x01, 0x02, 0x03, 0x01,
};
static const u8 oblink_config[67] = {
    0x09, 0x02, 0x43, 0x00, 0x02, 0x01, 0x00, 0xc0, 0x00, /* 67 bytes, 2 interfaces, self powered */
    0x09, 0x04, 0x00, 0x00, 0x01, 0x02, 0x02, 0x00, 0x00, /* interface 0: CDC, ACM, no protocol, one endpoint */
    0x05, 0x24, 0x00, 0x10, 0x01,                         /* CDC header, 1.10 */
    0x05, 0x24, 0x01, 0x00, 0x01,                         /* call management: none, data interface 1 */
    0x04, 0x24, 0x02, 0x02,                               /* ACM: line coding and line state */
    0x05, 0x24, 0x06, 0x00, 0x01,                         /* union: master 0, slave 1 */
    0x07, 0x05, 0x82, 0x03, 0x10, 0x00, 0x0b,             /* interrupt IN 0x82, 16 bytes, bInterval 11 (high speed: 2^10 microframes = 128 ms; 255 is not a high-speed exponent) */
    0x09, 0x04, 0x01, 0x00, 0x02, 0x0a, 0x00, 0x00, 0x00, /* interface 1: CDC data, two endpoints */
    0x07, 0x05, 0x01, 0x02, 0x00, 0x02, 0x00,             /* bulk OUT 0x01, 512 */
    0x07, 0x05, 0x81, 0x02, 0x00, 0x02, 0x00,             /* bulk IN 0x81, 512 */
};
static const u8 oblink_qualifier[10] = {0x0a, 0x06, 0x00, 0x02, 0x02, 0x00, 0x00, 0x40, 0x01, 0x00};
static const u8 oblink_vendor[18] = {0x12, 0x03, 'O', 0, 'p', 0, 'e', 0, 'n', 0, 'B', 0, 'o', 0, 'o', 0, 't', 0};
static const u8 oblink_product[32] = {0x20, 0x03, 'O', 0, 'p', 0, 'e', 0, 'n', 0, 'B', 0, 'o', 0, 'o', 0, 't', 0,
                                      ' ',  0,    'O', 0, 'B', 0, 'L', 0, 'i', 0, 'n', 0, 'k', 0};
static const u8 oblink_serial[14] = {0x0e, 0x03, 'O', 0, 'B', 0, 'L', 0, '-', 0, 'M', 0, '5', 0};

const u8 *dbg_desc_get(u8 type, u8 index, u16 *len) {
    switch (type) {
    case DESC_DEVICE:
        if (index != 0)
            return 0;
        *len = sizeof oblink_device;
        return oblink_device;
    case DESC_CONFIG:
        if (index != 0)
            return 0;
        *len = sizeof oblink_config;
        return oblink_config;
    case DESC_QUALIFIER:
        if (index != 0)
            return 0;
        *len = sizeof oblink_qualifier;
        return oblink_qualifier;
    case DESC_STRING:
        switch (index) {
        case 0:
            *len = sizeof str_langid;
            return str_langid;
        case 1:
            *len = sizeof oblink_vendor;
            return oblink_vendor;
        case 2:
            *len = sizeof oblink_product;
            return oblink_product;
        case 3:
            *len = sizeof oblink_serial;
            return oblink_serial;
        }
    }
    return 0;
}
