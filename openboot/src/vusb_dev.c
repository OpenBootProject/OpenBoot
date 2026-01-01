/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The virtual USB device (vusb_dev.h). Descriptor bytes: USB9 9.6, HID 6.2.1, HID Appendix E.6 (key array widened to 0..0xFF). */

#include "vusb_dev.h"
#include <string.h>

#define IF_LEN 25 /* interface 9 + HID 9 + endpoint 7 */

const u8 vusb_kbd_report_desc[65] = {
    0x05, 0x01, 0x09, 0x06, 0xA1, 0x01, 0x05, 0x07, 0x19, 0xE0, 0x29, 0xE7, 0x15, 0x00, 0x25, 0x01, 0x75,
    0x01, 0x95, 0x08, 0x81, 0x02, 0x95, 0x01, 0x75, 0x08, 0x81, 0x01, 0x95, 0x05, 0x75, 0x01, 0x05, 0x08,
    0x19, 0x01, 0x29, 0x05, 0x91, 0x02, 0x95, 0x01, 0x75, 0x03, 0x91, 0x01, 0x95, 0x06, 0x75, 0x08, 0x15,
    0x00, 0x26, 0xFF, 0x00, 0x05, 0x07, 0x19, 0x00, 0x2A, 0xFF, 0x00, 0x81, 0x00, 0xC0,
};

static const char *const strings[] = {"OpenBoot", "Built-in Keyboard"};

bool vusb_init(struct vusb_dev *d, const struct vusb_iface *ifs, u32 n, u16 pid, struct vinput_page *pg)
{
    u32 i, j, len = 9 + IF_LEN * n;
    u8 *p;

    if (n == 0 || n > VUSB_MAX_IFACES)
        return false;
    for (i = 0; i < n; i++) {
        if (ifs[i].ep_in == 0 || ifs[i].ep_in > 15)
            return false;
        for (j = 0; j < i; j++)
            if (ifs[j].ep_in == ifs[i].ep_in)
                return false;
    }
    if (len > VUSB_CFG_MAX)
        return false;
    memset(d, 0, sizeof *d);
    d->ifs = ifs;
    d->n_ifs = n;
    d->pid = pid;
    d->pg = pg;
    d->cfg_len = len;
    p = d->cfg;
    memcpy(p, (const u8[]){9, 2, len & 0xFF, len >> 8, n, 1, 0, 0x80, 0x32}, 9);
    p += 9;
    for (i = 0; i < n; i++, p += IF_LEN) {
        memcpy(p, (const u8[]){9, 4, i, 0, 1, 3, ifs[i].subclass, ifs[i].protocol, 0}, 9);
        memcpy(p + 9, (const u8[]){9, 0x21, 0x11, 0x01, 0, 1, 0x22, ifs[i].report_len & 0xFF, ifs[i].report_len >> 8}, 9);
        memcpy(p + 18, (const u8[]){7, 5, 0x80 | ifs[i].ep_in, 3, ifs[i].mps & 0xFF, ifs[i].mps >> 8, ifs[i].interval}, 7);
    }
    for (i = 0; i < n; i++)
        d->protocol[i] = 1;
    return true;
}

bool vusb_configured(const struct vusb_dev *d)
{
    return d->config != 0;
}

bool vusb_ep_in_valid(const struct vusb_dev *d, u32 ep)
{
    u32 i;

    for (i = 0; i < d->n_ifs; i++)
        if (d->ifs[i].ep_in == ep)
            return true;
    return false;
}

static void set_config(struct vusb_dev *d, u8 v)
{
    u32 i;

    d->config = v;
    d->pg->c.config = v;
    for (i = 0; i < d->n_ifs; i++)
        d->ifs[i].ops->configured(d->ifs[i].fn, v != 0);
}

void vusb_bus_reset(struct vusb_dev *d)
{
    u32 i;

    set_config(d, 0);
    d->remote_wakeup = 0;
    for (i = 0; i < d->n_ifs; i++) {
        d->protocol[i] = 1;
        d->idle[i] = 0;
        d->ifs[i].ops->set_protocol(d->ifs[i].fn, 1);
        d->ifs[i].ops->set_idle(d->ifs[i].fn, 0, 0);
    }
}

/* Copy an IN answer, truncated to wLength. */
static enum vusb_ctl reply(const struct vusb_setup *s, u8 *data, u32 *len, const u8 *src, u32 n)
{
    if (n > s->wLength)
        n = s->wLength;
    memcpy(data, src, n);
    *len = n;
    return VUSB_CTL_OK;
}

static enum vusb_ctl reply_byte(const struct vusb_setup *s, u8 *data, u32 *len, u8 v)
{
    return reply(s, data, len, &v, 1);
}

static enum vusb_ctl get_descriptor(struct vusb_dev *d, const struct vusb_setup *s, u8 *data, u32 *len, u32 now_ms)
{
    u8 type = s->wValue >> 8, idx = s->wValue & 0xFF;
    u8 tmp[VUSB_CFG_MAX];

    if (s->bmRequestType == 0x81) { /* interface: HID and report descriptors */
        if (s->wIndex >= d->n_ifs)
            return VUSB_CTL_STALL;
        if (type == 0x21)
            return reply(s, data, len, d->cfg + 9 + IF_LEN * s->wIndex + 9, 9);
        if (type != 0x22)
            return VUSB_CTL_STALL;
        vinput_ms_mark(d->pg, VX_MS_REPORT_DESC, now_ms - (u32)d->t0_ms);
        return reply(s, data, len, d->ifs[s->wIndex].report_desc, d->ifs[s->wIndex].report_len);
    }
    if (s->bmRequestType != 0x80)
        return VUSB_CTL_STALL;
    switch (type) {
    case 1:
        memcpy(tmp, (const u8[]){18, 1, 0x00, 0x02, 0, 0, 0, 64, VUSB_VID & 0xFF, VUSB_VID >> 8, d->pid & 0xFF, d->pid >> 8, 0x00, 0x01, 1, 2, 0, 1}, 18);
        vinput_ms_mark(d->pg, VX_MS_DEV_DESC, now_ms - (u32)d->t0_ms);
        return reply(s, data, len, tmp, 18);
    case 2:
        return idx == 0 ? reply(s, data, len, d->cfg, d->cfg_len) : VUSB_CTL_STALL;
    case 3:
        if (idx == 0)
            return reply(s, data, len, (const u8[]){4, 3, 9, 4}, 4);
        if (idx <= 2) {
            const char *str = strings[idx - 1];
            u32 i, c = 0;

            while (str[c])
                c++;

            tmp[0] = 2 + 2 * c;
            tmp[1] = 3;
            for (i = 0; i < c; i++) {
                tmp[2 + 2 * i] = str[i];
                tmp[3 + 2 * i] = 0;
            }
            return reply(s, data, len, tmp, tmp[0]);
        }
        return VUSB_CTL_STALL;
    default: /* qualifier (6), other-speed (7), BOS (0x0F): a full-speed-only device */
        return VUSB_CTL_STALL;
    }
}

static bool ep_ok(const struct vusb_dev *d, u16 wIndex)
{
    return (wIndex & 0xFFF0) == 0x80 && vusb_ep_in_valid(d, wIndex & 0xF);
}

static enum vusb_ctl hid_class(struct vusb_dev *d, const struct vusb_setup *s, u8 *data, u32 *len, u32 now_ms)
{
    const struct vusb_iface *f;
    u8 v;

    if (s->wIndex >= d->n_ifs)
        return VUSB_CTL_STALL;
    f = &d->ifs[s->wIndex];
    switch (s->bRequest | s->bmRequestType << 8) {
    case 0xA101: { /* GET_REPORT */
        u32 cap = s->wLength < VUSB_CFG_MAX ? s->wLength : VUSB_CFG_MAX;

        *len = 0;
        return f->ops->get_report(f->fn, s->wValue >> 8, s->wValue & 0xFF, data, cap, len);
    }
    case 0x2109: /* SET_REPORT */
        return f->ops->set_report(f->fn, s->wValue >> 8, s->wValue & 0xFF, data, *len, now_ms);
    case 0xA102: /* GET_IDLE */
        return reply_byte(s, data, len, d->idle[s->wIndex]);
    case 0x210A: /* SET_IDLE */
        v = s->wValue >> 8;
        d->idle[s->wIndex] = v;
        d->pg->c.idle = v;
        f->ops->set_idle(f->fn, v, now_ms);
        return VUSB_CTL_OK;
    case 0xA103: /* GET_PROTOCOL */
        return reply_byte(s, data, len, d->protocol[s->wIndex]);
    case 0x210B: /* SET_PROTOCOL */
        if (s->wValue > 1)
            return VUSB_CTL_STALL;
        d->protocol[s->wIndex] = s->wValue;
        d->pg->c.protocol = s->wValue;
        f->ops->set_protocol(f->fn, s->wValue);
        return VUSB_CTL_OK;
    default:
        return VUSB_CTL_STALL;
    }
}

enum vusb_ctl vusb_control(struct vusb_dev *d, const struct vusb_setup *s, u8 *data, u32 *len, u32 now_ms)
{
    static const u8 zero2[2];

    switch (s->bRequest | s->bmRequestType << 8) {
    case 0x8006:
    case 0x8106:
        return get_descriptor(d, s, data, len, now_ms);
    case 0x0009: /* SET_CONFIGURATION */
        if (s->wValue > 1)
            return VUSB_CTL_STALL;
        if (s->wValue)
            vinput_ms_mark(d->pg, VX_MS_CONFIGURED, now_ms - (u32)d->t0_ms);
        set_config(d, s->wValue);
        *len = 0;
        return VUSB_CTL_OK;
    case 0x8008:
        return reply_byte(s, data, len, d->config);
    case 0x8000:
    case 0x8100:
        return reply(s, data, len, zero2, 2);
    case 0x8200:
        return ep_ok(d, s->wIndex) ? reply(s, data, len, zero2, 2) : VUSB_CTL_STALL;
    case 0x0001: /* CLEAR_FEATURE, SET_FEATURE: device remote wakeup */
    case 0x0003:
        if (s->wValue != 1)
            return VUSB_CTL_STALL;
        d->remote_wakeup = s->bRequest == 3;
        *len = 0;
        return VUSB_CTL_OK;
    case 0x0201: /* endpoint halt */
    case 0x0203:
        if (s->wValue != 0 || !ep_ok(d, s->wIndex))
            return VUSB_CTL_STALL;
        *len = 0;
        return VUSB_CTL_OK;
    case 0x810A:
        return s->wIndex < d->n_ifs ? reply_byte(s, data, len, 0) : VUSB_CTL_STALL;
    case 0x010B: /* SET_INTERFACE: alt 0 only */
        if (s->wValue != 0 || s->wIndex >= d->n_ifs)
            return VUSB_CTL_STALL;
        *len = 0;
        return VUSB_CTL_OK;
    default:
        if ((s->bmRequestType & 0x7F) == 0x21)
            return hid_class(d, s, data, len, now_ms);
        return VUSB_CTL_STALL; /* includes SET_ADDRESS: xHCI's Address Device does it */
    }
}

bool vusb_in(struct vusb_dev *d, u32 ep, u8 *buf, u32 cap, u32 *len, u32 now_ms)
{
    u32 i;

    if (!d->config)
        return false;
    for (i = 0; i < d->n_ifs; i++)
        if (d->ifs[i].ep_in == ep)
            return d->ifs[i].ops->in_report(d->ifs[i].fn, buf, cap, len, now_ms);
    return false;
}
