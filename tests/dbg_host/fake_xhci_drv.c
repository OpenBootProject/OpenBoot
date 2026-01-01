// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include <string.h>
#include "fake_xhci_drv.h"

static u8 ram_store[FDRV_LEN];

static bool drv_rd(void *ctx, u64 ipa, void *dst, u32 len)
{
    struct fdrv *d = ctx;

    if (!vxhci_ipa_ok(d->ipa, d->len, ipa, len)) {
        d->bad_n++;
        return false;
    }
    d->rd_n++;
    if (len == 16 && ipa == d->erst)
        d->erst_reads++;
    memcpy(dst, d->ram + (ipa - d->ipa), len);
    return true;
}

static bool drv_wr(void *ctx, u64 ipa, const void *src, u32 len)
{
    struct fdrv *d = ctx;

    if (!vxhci_ipa_ok(d->ipa, d->len, ipa, len)) {
        d->bad_n++;
        return false;
    }
    d->wr_n++;
    memcpy(d->ram + (ipa - d->ipa), src, len);
    return true;
}

u8 *fdrv_ptr(struct fdrv *d, u64 ipa)
{
    return d->ram + (ipa - d->ipa);
}

static void w32(struct fdrv *d, u32 off, u32 v)
{
    d->now_us += 1000;
    vxhci_write(d->x, off, 4, v, d->now_us);
}

static void w64(struct fdrv *d, u32 off, u64 v)
{
    d->now_us += 1000;
    vxhci_write(d->x, off, 8, v, d->now_us);
}

void fdrv_init(struct fdrv *d, struct vxhci *x, struct vusb_dev *dev, struct vinput_page *pg, u32 er_trbs)
{
    memset(d, 0, sizeof *d);
    memset(ram_store, 0, sizeof ram_store);
    d->x = x;
    d->ram = ram_store;
    d->ipa = FDRV_IPA;
    d->len = FDRV_LEN;
    d->now_us = 1000000;
    d->cr = d->ipa + FDRV_CR;
    d->erst = d->ipa + FDRV_ERST;
    d->dcbaa = d->ipa + FDRV_DCBAA;
    d->in_ctx = d->ipa + FDRV_IN;
    d->out_ctx = d->ipa + FDRV_OUT;
    d->er = d->ipa + FDRV_ER;
    d->er_trbs = er_trbs;
    d->cr_trbs = FDRV_CR_TRBS;
    d->cr_cyc = d->er_cyc = d->ep0_cyc = d->in_cyc = 1;
    d->ep0_tr = d->ipa + FDRV_TR;
    d->in_tr = d->ipa + FDRV_TR + 0x3000;
    d->mem.ctx = d;
    d->mem.rd = drv_rd;
    d->mem.wr = drv_wr;
    vxhci_init(x, &d->mem, dev, pg, d->now_us);
}

bool fdrv_start(struct fdrv *d)
{
    u64 *erst = (u64 *)fdrv_ptr(d, d->erst), *dcbaa = (u64 *)fdrv_ptr(d, d->dcbaa);

    erst[0] = d->er;
    erst[1] = d->er_trbs;
    dcbaa[1] = d->out_ctx;
    w32(d, VX_USBCMD, VX_CMD_HCRST);
    w32(d, VX_CONFIG, 1);
    w64(d, VX_DCBAAP, d->dcbaa);
    w64(d, VX_CRCR, d->cr | VX_CRCR_RCS);
    w32(d, VX_ERSTSZ, 1);
    w64(d, VX_ERDP, d->er);
    w32(d, VX_ERSTBA, (u32)d->erst);
    w32(d, VX_ERSTBA + 4, (u32)(d->erst >> 32));
    w32(d, VX_IMAN, VX_IMAN_IE);
    w32(d, VX_USBCMD, VX_CMD_RS | VX_CMD_INTE);
    return !(d->x->usbsts & VX_STS_HCE);
}

void fdrv_post(struct fdrv *d, u32 type, u64 param, u32 ctrl)
{
    struct vxhci_trb *r = (struct vxhci_trb *)fdrv_ptr(d, d->cr), t = {param, 0, ctrl | type << 10 | d->cr_cyc};

    r[d->cr_idx++] = t;
    if (d->cr_idx == d->cr_trbs - 1) { /* the last slot is the Link back, toggling the cycle */
        struct vxhci_trb l = {d->cr, 0, VX_TRB_LINK << 10 | VX_TRB_TC | d->cr_cyc};

        r[d->cr_idx] = l;
        d->cr_idx = 0;
        d->cr_cyc ^= 1;
    }
}

void fdrv_db0(struct fdrv *d)
{
    w32(d, VX_DB0, 0);
}

u32 fdrv_events(struct fdrv *d, struct vxhci_trb *out, u32 max)
{
    struct vxhci_trb *r = (struct vxhci_trb *)fdrv_ptr(d, d->er);
    u32 n = 0;

    while (n < max && (r[d->er_idx].ctrl & 1) == d->er_cyc) {
        out[n++] = r[d->er_idx];
        if (++d->er_idx == d->er_trbs) {
            d->er_idx = 0;
            d->er_cyc ^= 1;
        }
    }
    if (n)
        w64(d, VX_ERDP, d->er + (u64)d->er_idx * 16 | VX_ERDP_EHB);
    return n;
}

u32 fdrv_cmd(struct fdrv *d, u32 type, u64 param, u32 ctrl, u32 *slot)
{
    struct vxhci_trb ev;

    fdrv_post(d, type, param, ctrl);
    fdrv_db0(d);
    while (fdrv_events(d, &ev, 1)) {
        if (VX_TRB_TYPE(ev.ctrl) != VX_TRB_EV_CMD_DONE)
            continue;
        if (slot)
            *slot = VX_TRB_SLOT(ev.ctrl);
        return ev.status >> 24;
    }
    return 0;
}

void fdrv_port_reset(struct fdrv *d)
{
    w32(d, VX_PORTSC, VX_PORTSC_PR);
}

static void put_trb(struct fdrv *d, u64 at, u64 param, u32 status, u32 ctrl)
{
    u32 *t = (u32 *)fdrv_ptr(d, at);

    t[0] = (u32)param;
    t[1] = (u32)(param >> 32);
    t[2] = status;
    __atomic_store_n(&t[3], ctrl, __ATOMIC_RELEASE); /* the cycle bit last, as a guest driver does */
}

void fdrv_ep0_post(struct fdrv *d, u32 type, u64 param, u32 status, u32 ctrl)
{
    put_trb(d, d->ep0_tr + (u64)d->ep0_idx++ * 16, param, status, ctrl | type << 10 | d->ep0_cyc);
}

void fdrv_db1(struct fdrv *d, u32 target)
{
    w32(d, VX_DB1, target);
}

void fdrv_in_raw(struct fdrv *d, u32 type, u64 param, u32 status, u32 flags)
{
    put_trb(d, d->in_tr + (u64)d->in_idx * 16, param, status, flags | type << 10 | d->in_cyc);
    if (++d->in_idx == FDRV_IN_TRB - 1) { /* the last slot is the Link back, toggling the cycle */
        put_trb(d, d->in_tr + (u64)d->in_idx * 16, d->in_tr, 0, VX_TRB_LINK << 10 | VX_TRB_TC | d->in_cyc);
        d->in_idx = 0;
        d->in_cyc ^= 1;
    }
}

void fdrv_in_put(struct fdrv *d, u32 n, u32 len, u32 flags)
{
    for (u32 i = 0; i < n; i++)
        fdrv_in_raw(d, VX_TRB_NORMAL, d->ipa + FDRV_REP + (u64)d->in_idx * 64, len, flags);
}

void fdrv_post_in(struct fdrv *d, u32 n, u32 len, u32 flags)
{
    fdrv_in_put(d, n, len, flags);
    fdrv_db1(d, 3);
}

u32 fdrv_take_in(struct fdrv *d, u8 (*rep)[8], u32 max)
{
    struct vxhci_trb e;
    u32 n = 0;

    while (n < max && fdrv_events(d, &e, 1)) {
        u32 cc = e.status >> 24;
        const struct vxhci_trb *t;

        if (VX_TRB_TYPE(e.ctrl) != VX_TRB_EV_TRANSFER || VX_TRB_EP(e.ctrl) != 3 || (cc != VX_CC_SUCCESS && cc != VX_CC_SHORT_PACKET))
            continue;
        t = (const struct vxhci_trb *)fdrv_ptr(d, e.param);
        memcpy(rep[n++], fdrv_ptr(d, t->param), 8);
    }
    return n;
}

u32 fdrv_ctrl(struct fdrv *d, const struct vusb_setup *s, u8 *buf, u32 *len, u32 trb_flags)
{
    u64 setup = s->bmRequestType | (u64)s->bRequest << 8 | (u64)s->wValue << 16 | (u64)s->wIndex << 32 | (u64)s->wLength << 48;
    bool in = s->bmRequestType & 0x80;
    u32 trt = s->wLength ? (in ? 3 : 2) : 0, code = 0, bytes = in ? s->wLength : *len;
    struct vxhci_trb e[16];

    fdrv_ep0_post(d, VX_TRB_SETUP, setup, 8, VX_TRB_IDT | trt << 16);
    if (s->wLength) {
        if (!in)
            memcpy(fdrv_ptr(d, d->ipa + FDRV_BUF), buf, *len);
        fdrv_ep0_post(d, VX_TRB_DATA, d->ipa + FDRV_BUF, bytes, (in ? VX_TRB_DIR_IN : 0) | trb_flags | (d->win ? VX_TRB_CH : 0));
        if (d->win)
            fdrv_ep0_post(d, VX_TRB_EVDATA, 0xED0000 + d->ep0_idx, 0, VX_TRB_CH | VX_TRB_IOC);
    }
    fdrv_ep0_post(d, VX_TRB_STATUS, 0, 0, (d->win ? VX_TRB_CH : VX_TRB_IOC) | (s->wLength && in ? 0 : VX_TRB_DIR_IN));
    if (d->win)
        fdrv_ep0_post(d, VX_TRB_EVDATA, 0xED0000 + d->ep0_idx, 0, VX_TRB_IOC);
    fdrv_db1(d, 1);
    d->nev = 0;
    for (u32 i = 0, n = fdrv_events(d, e, 16); i < n; i++) {
        if (VX_TRB_TYPE(e[i].ctrl) != VX_TRB_EV_TRANSFER)
            continue;
        d->ev[d->nev++] = e[i];
        if (!code || code == VX_CC_SUCCESS)
            code = e[i].status >> 24;
    }
    if (in && code != VX_CC_SUCCESS && code != VX_CC_SHORT_PACKET)
        bytes = 0;
    else if (in && d->nev && (d->ev[0].status >> 24) == VX_CC_SHORT_PACKET)
        bytes -= d->ev[0].status & 0xFFFFFF;
    if (in && bytes)
        memcpy(buf, fdrv_ptr(d, d->ipa + FDRV_BUF), bytes);
    if (in)
        *len = bytes;
    return code;
}

/* a GET_DESCRIPTOR-like request that is expected to complete (Success, or Short Packet when the descriptor is shorter) */
static bool ctl_ok(struct fdrv *d, u8 bm, u8 req, u16 val, u16 idx, u16 wlen, u32 *got)
{
    struct vusb_setup s = {bm, req, val, idx, wlen};
    u8 b[256];
    u32 len = 0, code = fdrv_ctrl(d, &s, b, &len, VX_TRB_ISP);

    if (got)
        *got = len;
    return code == VX_CC_SUCCESS || code == VX_CC_SHORT_PACKET;
}

/* an input context for Address Device: slot context, EP0 with the ring position the driver is at */
static void addr_ctx(struct fdrv *d, u32 mps)
{
    u32 *in = (u32 *)fdrv_ptr(d, d->in_ctx);

    memset(in, 0, 33 * 32);
    in[1] = 3;
    in[8] = 1u << 27 | 1u << 20;
    in[9] = 1u << 16;
    in[16 + 1] = VX_EP_TYPE_CONTROL << 3 | mps << 16;
    in[16 + 2] = (u32)(d->ep0_tr + (u64)d->ep0_idx * 16) | d->ep0_cyc;
    in[16 + 3] = (u32)((d->ep0_tr + (u64)d->ep0_idx * 16) >> 32);
}

bool fdrv_enumerate(struct fdrv *d)
{
    struct vxhci_trb e[8];
    u32 slot = 0, ival;
    u32 *in = (u32 *)fdrv_ptr(d, d->in_ctx);
    u8 cfg[64];
    struct vusb_setup s;
    u32 len = 0;

    if (!fdrv_start(d))
        return false;
    fdrv_events(d, e, 8);
    fdrv_port_reset(d);
    if (fdrv_cmd(d, VX_TRB_ENABLE_SLOT, 0, 0, &slot) != VX_CC_SUCCESS || slot != 1)
        return false;
    addr_ctx(d, 8);
    if (fdrv_cmd(d, VX_TRB_ADDRESS_DEV, d->in_ctx, 1u << 24 | VX_TRB_BSR_DC, NULL) != VX_CC_SUCCESS)
        return false;
    if (!ctl_ok(d, 0x80, 6, 0x0100, 0, 8, NULL))
        return false;
    fdrv_port_reset(d);
    addr_ctx(d, 64);
    if (fdrv_cmd(d, VX_TRB_ADDRESS_DEV, d->in_ctx, 1u << 24, NULL) != VX_CC_SUCCESS)
        return false;
    if (!ctl_ok(d, 0x80, 6, 0x0100, 0, 18, NULL) || !ctl_ok(d, 0x80, 6, 0x0200, 0, 9, NULL))
        return false;
    s = (struct vusb_setup){0x80, 6, 0x0200, 0, 34};
    if (fdrv_ctrl(d, &s, cfg, &(u32){0}, VX_TRB_ISP) != VX_CC_SUCCESS)
        return false;
    ival = cfg[33]; /* bInterval of the endpoint descriptor at 9 + 9 + 9 + 6 */
    if (!ctl_ok(d, 0x80, 6, 0x0300, 0, 255, NULL) || !ctl_ok(d, 0x80, 6, 0x0302, 0x0409, 255, NULL) ||
        !ctl_ok(d, 0x80, 6, 0x0301, 0x0409, 255, NULL))
        return false;
    if (!ctl_ok(d, 0x00, 9, 1, 0, 0, NULL))
        return false;
    memset(in, 0, 33 * 32);
    in[1] = 1 | 1u << 3;
    in[8] = 3u << 27 | 1u << 20;
    in[8 + 8 * 3 + 0] = (3 + (31 - (u32)__builtin_clz(ival ? ival : 1))) << 16; /* interval 2^n * 125 us, n = 3 + log2(bInterval) */
    in[8 + 8 * 3 + 1] = VX_EP_TYPE_INT_IN << 3 | 8u << 16;
    in[8 + 8 * 3 + 2] = (u32)d->in_tr | 1;
    in[8 + 8 * 3 + 3] = (u32)(d->in_tr >> 32);
    if (fdrv_cmd(d, VX_TRB_CONFIGURE_EP, d->in_ctx, 1u << 24, NULL) != VX_CC_SUCCESS)
        return false;
    if (!ctl_ok(d, 0x21, 0x0A, 0, 0, 0, NULL) || !ctl_ok(d, 0x81, 6, 0x2200, 0, 65, &len) || len != 65)
        return false;
    fdrv_post_in(d, 2, 8, VX_TRB_IOC | VX_TRB_ISP);
    return !(d->x->usbsts & VX_STS_HCE);
}
