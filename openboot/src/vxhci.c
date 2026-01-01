/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The virtual xHCI (xHCI 1.1 5.3-5.6, 7.1, 7.2, 4.6, 4.9): the register file, two ports, two slots, one interrupter, the command
 * ring, the event ring and the slot and endpoint contexts of the inbox command set. Port 1 is the HID keyboard (interrupt-IN),
 * port 2 vMSC (control, one bulk IN and one bulk OUT endpoint). Guest memory is reached only through
 * x->mem; a refused access is a Host Controller Error and stops every ring until HCRST. */

#include "vmsc.h"
#include "vusb_dev.h"
#include "vxhci.h"
#include <string.h>

static bool running(const struct vxhci *x)
{
    return !(x->usbsts & VX_STS_HCH);
}

static u32 mfindex(const struct vxhci *x, u64 now_us)
{
    return running(x) ? (u32)((now_us / 125) & 0x3FFF) : x->mf_frozen;
}

static u32 rel_ms(const struct vxhci *x, u64 now_us)
{
    return now_us >= x->t0_us ? (u32)((now_us - x->t0_us) / 1000) : 0;
}

static void mark(struct vxhci *x, u32 ms)
{
    if (x->pg)
        vinput_ms_mark(x->pg, ms, rel_ms(x, x->now_us));
}

static void mirror(struct vxhci *x)
{
    struct vinput_counters *c;

    if (!x->pg)
        return;
    c = &x->pg->c;
    c->usbcmd = x->usbcmd;
    c->usbsts = x->usbsts;
    c->portsc = x->portsc[0];
    c->iman = x->iman;
    c->slot_state = x->slot[0].on ? x->slot[0].state : 0;
    c->dev_addr = x->slot[0].addr;
    c->s2_state = x->slot[1].on ? x->slot[1].state : 0;
    c->s2_ep3 = x->slot[1].ep[3].state;
    c->s2_ep4 = x->slot[1].ep[4].state;
    c->msc_present = x->msc != NULL;
    if (x->msc) {
        c->msc_rd[0] = x->msc->rd[0];
        c->msc_rd[1] = x->msc->rd[1];
        c->msc_bad_cbw = x->msc->bad_cbw;
    }
}

/* One trace entry (vinput_page.h): a command, an EP0 transfer TRB or an EP0/port event. A refusal (site != 0) is also kept as the first
 * one; a device Stall (td_stall) is not one. EL2 memory only, no output; the caller holds vx_lock. A monitor read of the ring can tear
 * by one entry (one memcpy, no seqlock). */
static void trace(struct vxhci *x, u32 kind, u32 slot, u32 ep, u32 cc, u32 site, u64 param, u32 status, u32 ctrl)
{
    struct vinput_trace *t;
    struct vinput_trace_rec *r;

    if (!x->pg)
        return;
    t = &x->pg->tr;
    r = &t->r[t->n % VINPUT_TRACE_SLOTS];
    r->d[0] = (u32)param;
    r->d[1] = (u32)(param >> 32);
    r->d[2] = status;
    r->d[3] = ctrl;
    r->kind = (u8)kind;
    r->site = (u8)site;
    r->slot = (u8)slot;
    r->ep = (u8)ep;
    r->cc = (u8)cc;
    r->seq = (u16)t->n;
    if (site && site != VXS_TD_STALL) { /* a device Stall is the device's answer, counted in `stalls`; it is no refusal */
        if (!t->refused)
            t->first = *r;
        t->refused++;
    }
    t->n++;
}

static u32 refuse(struct vxhci *x, u32 site, u32 cc)
{
    x->site = (u8)site;
    return cc;
}

/* A refused guest access: the model stops until HCRST (Review Focus 1) */
static void set_hce(struct vxhci *x)
{
    if (x->hce)
        return;
    x->hce = true;
    x->usbsts |= VX_STS_HCE;
    if (x->pg)
        x->pg->c.bad_dma++;
    mark(x, VX_MS_HCE);
}

static bool gread(struct vxhci *x, u64 ipa, void *dst, u32 len)
{
    if (x->hce)
        return false;
    if (x->mem.rd && x->mem.rd(x->mem.ctx, ipa, dst, len))
        return true;
    set_hce(x);
    return false;
}

static bool gwrite(struct vxhci *x, u64 ipa, const void *src, u32 len)
{
    if (x->hce)
        return false;
    if (x->mem.wr && x->mem.wr(x->mem.ctx, ipa, src, len))
        return true;
    set_hce(x);
    return false;
}

static void reset_regs(struct vxhci *x)
{
    x->usbcmd = 0;
    x->usbsts = VX_STS_HCH;
    x->dnctrl = 0;
    x->config = 0;
    x->dcbaap[0] = x->dcbaap[1] = 0;
    x->iman = 0;
    x->imod = VX_IMOD_RESET;
    x->erstsz = 0;
    x->erstba[0] = x->erstba[1] = 0;
    x->erdp[0] = x->erdp[1] = 0;
    x->mf_frozen = 0;
    x->portsc[0] = x->dev ? VX_PORTSC_ATTACHED : VX_PORTSC_EMPTY;
    x->portsc[1] = x->msc ? VX_PORTSC_ATTACHED_HS : VX_PORTSC_EMPTY;
    x->hce = false;
    x->cr_deq = 0;
    x->cr_ccs = 0;
    x->crr = x->cr_wait = x->crs_pending = false;
    x->er_seg = 0;
    x->er_size = x->er_enq = 0;
    x->er_pcs = 0;
    x->psc_pending = 0;
    x->ehb_clr = x->xfer_wait = false;
    memset(x->slot, 0, sizeof x->slot);
}

void vxhci_attach_msc(struct vxhci *x, struct vmsc *m)
{
    x->msc = m;
    x->portsc[1] = m ? VX_PORTSC_ATTACHED_HS : VX_PORTSC_EMPTY;
    mirror(x);
}

void vxhci_init(struct vxhci *x, const struct vxhci_mem *mem, struct vusb_dev *dev, struct vinput_page *pg, u64 now_us)
{
    u8 *p = (u8 *)x;

    for (u32 i = 0; i < sizeof *x; i++)
        p[i] = 0;
    if (mem)
        x->mem = *mem;
    x->dev = dev;
    x->pg = pg;
    x->t0_us = x->now_us = now_us;
    x->usblegsup = VX_USBLEGSUP_VAL;
    reset_regs(x);
    mirror(x);
}

bool vxhci_irq(const struct vxhci *x)
{
    return (x->usbcmd & VX_CMD_INTE) && (x->iman & VX_IMAN_IE) && (x->iman & VX_IMAN_IP);
}

/* ---- event ring (xHCI 4.9.4) ---- */

static u32 er_free(const struct vxhci *x) /* events that fit before the ring is full */
{
    u64 p = ((u64)x->erdp[1] << 32 | x->erdp[0]) & ~0xFULL;

    if (!x->er_size || p < x->er_seg || p >= x->er_seg + (u64)x->er_size * 16)
        return 0; /* no ring, or ERDP outside it: full */
    return (u32)((p - x->er_seg) / 16 + x->er_size - x->er_enq - 1) % x->er_size;
}

static bool er_pending(const struct vxhci *x) /* events remain past ERDP */
{
    u64 p = ((u64)x->erdp[1] << 32 | x->erdp[0]) & ~0xFULL;

    return x->er_size && p >= x->er_seg && p < x->er_seg + (u64)x->er_size * 16 && (p - x->er_seg) / 16 != x->er_enq;
}

/* The caller checked er_free() for every event it posts. Dwords 0-2, a release fence, then dword 3 with the cycle bit. */
static void ev_post(struct vxhci *x, u64 param, u32 status, u32 ctrl)
{
    u32 d[3] = {(u32)param, (u32)(param >> 32), status}, c = ctrl | x->er_pcs;
    u64 at = x->er_seg + (u64)x->er_enq * 16;
    u32 type = VX_TRB_TYPE(ctrl);

    if (type == VX_TRB_EV_PORT || (type == VX_TRB_EV_TRANSFER && VX_TRB_EP(ctrl) <= 1))
        trace(x, VXT_EVENT, VX_TRB_SLOT(ctrl), VX_TRB_EP(ctrl), status >> 24, VXS_NONE, param, status, ctrl);
    if (!gwrite(x, at, d, 12))
        return;
    __atomic_thread_fence(__ATOMIC_RELEASE);
    if (!gwrite(x, at + 12, &c, 4))
        return;
    if (++x->er_enq == x->er_size) {
        x->er_enq = 0;
        x->er_pcs ^= 1;
    }
    x->iman |= VX_IMAN_IP;
    x->usbsts |= VX_STS_EINT;
    x->erdp[0] |= VX_ERDP_EHB;
    if (x->pg)
        x->pg->c.events++;
}

static bool ev_room(struct vxhci *x, u32 n)
{
    if (er_free(x) >= n)
        return true;
    if (x->pg)
        x->pg->c.ev_full++;
    return false;
}

static void flush_events(struct vxhci *x)
{
    if (x->hce || !running(x))
        return;
    for (u32 p = 0; p < VX_PORTS; p++) {
        if ((x->psc_pending >> p & 1) && ev_room(x, 1)) {
            x->psc_pending &= (u8)~(1u << p);
            x->usbsts |= VX_STS_PCD;
            ev_post(x, (u64)(p + 1) << 24, VX_CC_SUCCESS << 24, VX_TRB_EV_PORT << 10);
        }
    }
    if (x->crs_pending && ev_room(x, 1)) {
        x->crs_pending = false;
        ev_post(x, x->cr_deq, VX_CC_CMD_RING_STOPPED << 24, VX_TRB_EV_CMD_DONE << 10);
    }
}

/* ERSTBA written (its high dword or a qword): read the one ERST entry and check the whole segment lies in guest RAM */
static void erstba_act(struct vxhci *x)
{
    u64 erst = ((u64)x->erstba[1] << 32 | x->erstba[0]) & ~0x3FULL, ent[2], last;
    u32 size;
    u8 probe;

    if (x->hce)
        return;
    if (x->erstsz != 1 || !gread(x, erst, ent, 16))
        goto bad;
    size = (u32)ent[1] & 0xFFFF;
    if (size < 16 || size > 4096)
        goto bad;
    x->er_seg = ent[0] & ~0x3FULL;
    last = x->er_seg + (u64)size * 16 - 1;
    if (last < x->er_seg || !gread(x, x->er_seg, &probe, 1) || !gread(x, last, &probe, 1)) /* one window: both ends in, all in */
        goto bad;
    x->er_size = size;
    x->er_enq = 0;
    x->er_pcs = 1;
    return;
bad:
    x->er_size = 0; /* no ring: nothing is ever written to it */
    set_hce(x);
}

/* ---- the one slot: contexts the guest reads (xHCI 6.2) ---- */

static void out_rmw(struct vxhci *x, const struct vx_slot *s, u32 off, u32 mask, u32 val)
{
    u32 d;

    if (!gread(x, s->dev_ctx + off, &d, 4))
        return;
    d = (d & ~mask) | (val & mask);
    gwrite(x, s->dev_ctx + off, &d, 4);
}

static u32 sid(const struct vxhci *x, const struct vx_slot *s) /* the slot id */
{
    return (u32)(s - x->slot) + 1;
}

static void ep_out_state(struct vxhci *x, const struct vx_slot *s, u32 dci)
{
    out_rmw(x, s, VX_CTX_SIZE * dci, 7, s->ep[dci].state);
}

static void ep_out_deq(struct vxhci *x, const struct vx_slot *s, u32 dci)
{
    u64 v = s->ep[dci].deq | s->ep[dci].dcs;

    gwrite(x, s->dev_ctx + VX_CTX_SIZE * dci + 8, &v, 8);
}

static u32 highest_dci(const struct vx_slot *s)
{
    u32 dci = 31;

    while (dci > 1 && s->ep[dci].state == VX_EP_DISABLED)
        dci--;
    return dci;
}

static void slot_out(struct vxhci *x, const struct vx_slot *s)
{
    out_rmw(x, s, 0, 0x1Fu << 27, highest_dci(s) << 27);
    out_rmw(x, s, 12, 0xFFu | 0x1Fu << 27, s->addr | (u32)s->state << 27);
}

static void ep_disable(struct vxhci *x, struct vx_slot *s, u32 dci)
{
    memset(&s->ep[dci], 0, sizeof s->ep[dci]);
    ep_out_state(x, s, dci);
}

static void ep_set(struct vx_slot *s, u32 dci, const u32 *c)
{
    struct vxhci_ep *e = &s->ep[dci];

    e->state = VX_EP_RUNNING;
    e->type = c[1] >> 3 & 7;
    e->mps = c[1] >> 16;
    e->deq = ((u64)c[3] << 32 | c[2]) & ~0xFULL;
    e->dcs = c[2] & 1;
    e->seen = false;
}

/* ---- commands (xHCI 4.6) ---- */

static struct vx_slot *slot_of(struct vxhci *x, u32 id)
{
    return id >= 1 && id <= VX_SLOTS && x->slot[id - 1].on ? &x->slot[id - 1] : NULL;
}

/* A device sits on root port `port` (1: the keyboard, 2: vMSC) and the port is enabled */
static bool port_ok(const struct vxhci *x, u32 port)
{
    return port >= 1 && port <= VX_PORTS && (port == 1 ? x->dev != NULL : x->msc != NULL) && (x->portsc[port - 1] & VX_PORTSC_PED);
}

/* A bus reset reaches the device on the port: the keyboard's configuration, or vMSC's configuration and Bulk-Only state */
static void port_dev_reset(struct vxhci *x, u32 port)
{
    if (port == 2) {
        if (x->msc) {
            x->msc->config = 0;
            vmsc_bot_reset(x->msc);
        }
    } else if (x->dev) {
        vusb_bus_reset(x->dev);
    }
}

/* The lowest free slot: which device it serves is decided by the root port in Address Device */
static u32 cmd_enable_slot(struct vxhci *x, u32 *slot)
{
    for (u32 i = 0; i < VX_SLOTS; i++) {
        struct vx_slot *s = &x->slot[i];

        if (s->on)
            continue;
        memset(s, 0, sizeof *s);
        s->on = true;
        s->state = VX_SLOT_ENABLED;
        *slot = i + 1;
        mark(x, VX_MS_SLOT);
        return VX_CC_SUCCESS;
    }
    return refuse(x, VXS_CMD_ENABLE, VX_CC_NO_SLOTS);
}

static u32 cmd_disable_slot(struct vx_slot *s)
{
    memset(s, 0, sizeof *s);
    return VX_CC_SUCCESS;
}

static u32 cmd_address(struct vxhci *x, struct vx_slot *s, const struct vxhci_trb *t)
{
    u32 in[24], out[16], port; /* input control, slot, EP0 contexts */
    bool bsr = t->ctrl & VX_TRB_BSR_DC;
    u64 dc;

    if (s->state >= VX_SLOT_ADDRESSED)
        return refuse(x, VXS_CMD_ADDR_STATE, VX_CC_CONTEXT_STATE);
    if (!gread(x, t->param & ~0xFULL, in, sizeof in))
        return 0;
    if ((in[1] & 3) != 3)
        return refuse(x, VXS_CMD_ADDR_FLAGS, VX_CC_PARAMETER);
    port = in[9] >> 16 & 0xFF;
    if (!port_ok(x, port))
        return refuse(x, VXS_CMD_ADDR_PORT, VX_CC_TRB_ERROR);
    for (u32 i = 0; i < VX_SLOTS; i++) /* one device, one slot */
        if (&x->slot[i] != s && x->slot[i].on && x->slot[i].port == port)
            return refuse(x, VXS_CMD_ADDR_PORT, VX_CC_TRB_ERROR);
    if ((in[17] >> 3 & 7) != VX_EP_TYPE_CONTROL)
        return refuse(x, VXS_CMD_ADDR_EPTYPE, VX_CC_PARAMETER);
    if (!gread(x, ((u64)x->dcbaap[1] << 32 | x->dcbaap[0]) + 8 * sid(x, s), &dc, 8))
        return 0;
    s->dev_ctx = dc & ~0x3FULL;
    memcpy(out, in + 8, sizeof out);
    s->port = (u8)port;
    s->state = bsr ? VX_SLOT_DEFAULT : VX_SLOT_ADDRESSED;
    s->addr = bsr ? 0 : (u8)sid(x, s);
    out[3] = (out[3] & ~(0xFFu | 0x1Fu << 27)) | s->addr | (u32)s->state << 27;
    out[8] = (out[8] & ~7u) | VX_EP_RUNNING;
    if (!gwrite(x, s->dev_ctx, out, sizeof out))
        return 0;
    ep_set(s, 1, in + 16);
    if (!bsr && port == 1)
        mark(x, VX_MS_ADDRESSED);
    return VX_CC_SUCCESS;
}

/* Which endpoints the device on the slot's port has: the keyboard an interrupt-IN, vMSC DCI 3 (bulk IN) and DCI 4 (bulk OUT) */
static bool ep_dci_ok(const struct vxhci *x, const struct vx_slot *s, u32 dci)
{
    if (s->port == 2)
        return x->msc && (dci == 3 || dci == 4);
    return (dci & 1) && x->dev && vusb_ep_in_valid(x->dev, (dci - 1) / 2);
}

static bool ep_type_ok(const struct vx_slot *s, u32 dci, u32 type)
{
    if (s->port == 2)
        return type == (dci == 3 ? VX_EP_TYPE_BULK_IN : VX_EP_TYPE_BULK_OUT);
    return type == VX_EP_TYPE_INT_IN;
}

static u32 cmd_configure(struct vxhci *x, struct vx_slot *s, const struct vxhci_trb *t)
{
    u64 in = t->param & ~0xFULL;
    u32 ctl[2], add, drop, c[8], dci;
    bool added = false;

    if (s->state < VX_SLOT_ADDRESSED)
        return refuse(x, VXS_CMD_CFG_STATE, VX_CC_CONTEXT_STATE);
    if (t->ctrl & VX_TRB_BSR_DC) { /* deconfigure */
        for (dci = 2; dci < 32; dci++)
            if (s->ep[dci].state != VX_EP_DISABLED)
                ep_disable(x, s, dci);
        s->state = VX_SLOT_ADDRESSED;
        slot_out(x, s);
        return VX_CC_SUCCESS;
    }
    if (!gread(x, in, ctl, 8))
        return 0;
    drop = ctl[0] & ~3u;
    add = ctl[1] & ~3u;
    for (dci = 2; dci < 32; dci++) { /* check every added endpoint before changing any */
        if (!(add >> dci & 1))
            continue;
        if (!ep_dci_ok(x, s, dci))
            return refuse(x, VXS_CMD_CFG_EP, VX_CC_PARAMETER);
        if (!gread(x, in + VX_CTX_SIZE + VX_CTX_SIZE * dci, c, sizeof c))
            return 0;
        if (!ep_type_ok(s, dci, c[1] >> 3 & 7))
            return refuse(x, VXS_CMD_CFG_EP, VX_CC_PARAMETER);
    }
    for (dci = 2; dci < 32; dci++)
        if ((drop >> dci & 1) && s->ep[dci].state != VX_EP_DISABLED)
            ep_disable(x, s, dci);
    for (dci = 2; dci < 32; dci++) {
        if (!(add >> dci & 1))
            continue;
        if (!gread(x, in + VX_CTX_SIZE + VX_CTX_SIZE * dci, c, sizeof c))
            return 0;
        if (!ep_type_ok(s, dci, c[1] >> 3 & 7)) /* the guest may have changed it since the first read */
            return refuse(x, VXS_CMD_CFG_EP, VX_CC_PARAMETER);
        c[0] = (c[0] & ~7u) | VX_EP_RUNNING;
        if (!gwrite(x, s->dev_ctx + VX_CTX_SIZE * dci, c, sizeof c))
            return 0;
        ep_set(s, dci, c);
        added = true;
    }
    s->state = highest_dci(s) >= 2 ? VX_SLOT_CONFIGURED : VX_SLOT_ADDRESSED;
    slot_out(x, s);
    if (added)
        mark(x, VX_MS_EP_RUNNING);
    return VX_CC_SUCCESS;
}

static u32 cmd_evaluate(struct vxhci *x, struct vx_slot *s, const struct vxhci_trb *t)
{
    u64 in = t->param & ~0xFULL;
    u32 ctl[2], c[8];

    if (s->state < VX_SLOT_DEFAULT)
        return refuse(x, VXS_CMD_EVAL_STATE, VX_CC_CONTEXT_STATE);
    if (!gread(x, in, ctl, 8))
        return 0;
    if (ctl[1] & 1) { /* the slot's max exit latency (dword 1 low half) and interrupter target (dword 2 top 10 bits) */
        if (!gread(x, in + VX_CTX_SIZE, c, sizeof c))
            return 0;
        out_rmw(x, s, 4, 0xFFFF, c[1]);
        out_rmw(x, s, 8, 0x3FFu << 22, c[2]);
    }
    if (ctl[1] & 2) { /* EP0's max packet size */
        if (!gread(x, in + 2 * VX_CTX_SIZE, c, sizeof c))
            return 0;
        out_rmw(x, s, VX_CTX_SIZE + 4, 0xFFFFu << 16, c[1]);
        s->ep[1].mps = c[1] >> 16;
    }
    return VX_CC_SUCCESS;
}

static u32 cmd_reset_ep(struct vxhci *x, struct vx_slot *s, u32 dci)
{
    if (s->ep[dci].state != VX_EP_HALTED)
        return refuse(x, VXS_CMD_EP_STATE, VX_CC_CONTEXT_STATE);
    s->ep[dci].state = VX_EP_STOPPED;
    ep_out_state(x, s, dci);
    return VX_CC_SUCCESS;
}

static u32 cmd_stop_ep(struct vxhci *x, struct vx_slot *s, u32 dci)
{
    struct vxhci_ep *e = &s->ep[dci];

    if (e->state == VX_EP_DISABLED)
        return refuse(x, VXS_CMD_EP_DISABLED, VX_CC_EP_NOT_ENABLED);
    if (e->state != VX_EP_RUNNING)
        return VX_CC_SUCCESS; /* stopped or halted: nothing to do, no event (as QEMU) */
    e->state = VX_EP_STOPPED;
    if (e->seen) { /* the TRB at the dequeue was already taken: it gets a Stopped event with its full length as residual */
        struct vxhci_trb tr;

        if (!gread(x, e->deq, &tr, sizeof tr))
            return 0;
        ev_post(x, e->deq, VX_CC_STOPPED << 24 | (tr.status & 0x1FFFF), VX_TRB_EV_TRANSFER << 10 | dci << 16 | sid(x, s) << 24);
        e->seen = false;
    }
    ep_out_state(x, s, dci);
    ep_out_deq(x, s, dci);
    return VX_CC_SUCCESS;
}

static u32 cmd_set_deq(struct vxhci *x, struct vx_slot *s, u32 dci, u64 param)
{
    struct vxhci_ep *e = &s->ep[dci];

    if (e->state != VX_EP_STOPPED)
        return refuse(x, VXS_CMD_EP_STATE, VX_CC_CONTEXT_STATE);
    e->deq = param & ~0xFULL;
    e->dcs = param & 1;
    e->seen = false;
    ep_out_deq(x, s, dci);
    return VX_CC_SUCCESS;
}

static u32 cmd_reset_dev(struct vxhci *x, struct vx_slot *s)
{
    if (s->state == VX_SLOT_ENABLED)
        return refuse(x, VXS_CMD_DEV_STATE, VX_CC_CONTEXT_STATE);
    for (u32 dci = 2; dci < 32; dci++)
        if (s->ep[dci].state != VX_EP_DISABLED)
            ep_disable(x, s, dci);
    s->state = VX_SLOT_DEFAULT;
    s->addr = 0;
    port_dev_reset(x, s->port);
    slot_out(x, s);
    return VX_CC_SUCCESS;
}

/* The completion code, or 0 when the controller error stopped it (no event). *slot is the id the completion carries. */
static u32 do_cmd(struct vxhci *x, const struct vxhci_trb *t, u32 *slot)
{
    u32 type = VX_TRB_TYPE(t->ctrl), dci = VX_TRB_EP(t->ctrl);
    struct vx_slot *s;

    *slot = VX_TRB_SLOT(t->ctrl);
    switch (type) {
    case VX_TRB_ENABLE_SLOT: return cmd_enable_slot(x, slot);
    case VX_TRB_NOOP_CMD: return VX_CC_SUCCESS;
    case VX_TRB_GET_PORT_BW: {
        u8 pct[VX_PORTS] = {90, 90}; /* ports 1 and 2, percent free */

        return gwrite(x, (t->param & ~0xFULL) + 1, pct, sizeof pct) ? VX_CC_SUCCESS : 0;
    }
    case VX_TRB_DISABLE_SLOT: case VX_TRB_ADDRESS_DEV: case VX_TRB_CONFIGURE_EP: case VX_TRB_EVALUATE_CTX:
    case VX_TRB_RESET_EP: case VX_TRB_STOP_EP: case VX_TRB_SET_TR_DEQ: case VX_TRB_RESET_DEV:
        break;
    default:
        return refuse(x, VXS_CMD_TYPE, VX_CC_TRB_ERROR);
    }
    s = slot_of(x, *slot);
    if (!s)
        return refuse(x, VXS_CMD_SLOT, VX_CC_SLOT_NOT_ENABLED);
    switch (type) {
    case VX_TRB_DISABLE_SLOT: return cmd_disable_slot(s);
    case VX_TRB_ADDRESS_DEV: return cmd_address(x, s, t);
    case VX_TRB_CONFIGURE_EP: return cmd_configure(x, s, t);
    case VX_TRB_EVALUATE_CTX: return cmd_evaluate(x, s, t);
    case VX_TRB_RESET_DEV: return cmd_reset_dev(x, s);
    }
    if (dci < 1)
        return refuse(x, VXS_CMD_EP_DCI, VX_CC_PARAMETER);
    if (type == VX_TRB_STOP_EP)
        return cmd_stop_ep(x, s, dci);
    if (s->ep[dci].state == VX_EP_DISABLED && type == VX_TRB_SET_TR_DEQ)
        return refuse(x, VXS_CMD_EP_DISABLED, VX_CC_EP_NOT_ENABLED);
    return type == VX_TRB_RESET_EP ? cmd_reset_ep(x, s, dci) : cmd_set_deq(x, s, dci, t->param);
}

/* events this command can produce: Stop Endpoint on a waiting TRB posts a Transfer Event before the completion */
static u32 cmd_events(struct vxhci *x, const struct vxhci_trb *t)
{
    u32 dci = VX_TRB_EP(t->ctrl);
    struct vx_slot *s = slot_of(x, VX_TRB_SLOT(t->ctrl));

    if (VX_TRB_TYPE(t->ctrl) == VX_TRB_STOP_EP && s && dci >= 1 && s->ep[dci].state == VX_EP_RUNNING && s->ep[dci].seen)
        return 2;
    return 1;
}

/* Doorbell 0: at most 64 TRB reads per call; a cycle mismatch ends the call */
static void cmd_ring_run(struct vxhci *x)
{
    if (x->hce || !running(x))
        return;
    x->crr = true;
    for (u32 n = 0; n < 64; n++) {
        struct vxhci_trb t;
        u32 slot, code;

        if (!gread(x, x->cr_deq, &t, sizeof t) || (t.ctrl & VX_TRB_C) != x->cr_ccs)
            return;
        if (VX_TRB_TYPE(t.ctrl) == VX_TRB_LINK) {
            x->cr_deq = t.param & ~0xFULL;
            if (t.ctrl & VX_TRB_TC)
                x->cr_ccs ^= 1;
            continue;
        }
        if (!ev_room(x, cmd_events(x, &t))) {
            x->cr_wait = true;
            return;
        }
        x->site = VXS_NONE;
        code = do_cmd(x, &t, &slot);
        trace(x, VXT_CMD, slot, VX_TRB_EP(t.ctrl), code, x->site, t.param, t.status, t.ctrl);
        if (x->hce)
            return;
        if (x->pg) {
            x->pg->c.cmds++;
            if (code != VX_CC_SUCCESS)
                x->pg->c.cmd_errors++;
        }
        ev_post(x, x->cr_deq, code << 24, VX_TRB_EV_CMD_DONE << 10 | slot << 24);
        x->cr_deq += 16;
    }
}

/* ---- transfers (xHCI 4.9.2, 4.10, 6.4.1) ---- */

#define XFER_BUDGET 64 /* TRB reads per call and ring */
#define TD_MAX 16      /* TRBs of one EP0 control TD */
#define IN_CHAIN_MAX 4 /* TRBs of one interrupt-IN TD */

struct ring_cur {
    u64 at;
    u8 cyc;
};

struct td_trb {
    struct vxhci_trb t;
    u64 at;
};

/* The cycle dword first: only a TRB the guest has finished writing (it stores that dword last) is read further */
static bool read_trb(struct vxhci *x, u64 at, u8 cyc, struct vxhci_trb *t)
{
    u32 d[3], c;

    if (!gread(x, at + 12, &c, 4) || (c & VX_TRB_C) != cyc)
        return false;
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    if (!gread(x, at, d, 12))
        return false;
    t->param = (u64)d[1] << 32 | d[0];
    t->status = d[2];
    t->ctrl = c;
    return true;
}

/* The next TRB of a transfer ring with the cursor's cycle bit, Links followed (each read counts). The cursor stays on it. */
static bool ring_peek(struct vxhci *x, struct ring_cur *c, struct vxhci_trb *t, u32 *budget)
{
    while (*budget) {
        (*budget)--;
        if (!read_trb(x, c->at, c->cyc, t))
            return false;
        if (VX_TRB_TYPE(t->ctrl) != VX_TRB_LINK)
            return true;
        c->at = t->param & ~0xFULL;
        if (t->ctrl & VX_TRB_TC)
            c->cyc ^= 1;
    }
    return false;
}

/* A Transfer Event; the caller checked ev_room() */
static void tev(struct vxhci *x, const struct vx_slot *sl, u32 dci, u64 param, u32 cc, u32 length, u32 flags)
{
    ev_post(x, param, cc << 24 | (length & 0xFFFFFF), VX_TRB_EV_TRANSFER << 10 | dci << 16 | sid(x, sl) << 24 | flags);
}

/* An error or stall on the TRB t at `at`: its event, the endpoint Halted, the dequeue on the next TRB; `site` names the refusal
 * in the trace */
static void ep_halt(struct vxhci *x, struct vx_slot *sl, u32 dci, u32 cc, u32 site, const struct vxhci_trb *t, u64 at, u32 residual)
{
    struct vxhci_ep *e = &sl->ep[dci];
    u8 cyc = t->ctrl & VX_TRB_C;

    trace(x, VXT_XFER, sid(x, sl), dci, cc, site, t->param, t->status, t->ctrl);
    tev(x, sl, dci, at, cc, residual, 0);
    e->state = VX_EP_HALTED;
    e->deq = at + 16;
    e->dcs = cyc;
    e->seen = false;
    ep_out_state(x, sl, dci);
    ep_out_deq(x, sl, dci);
    if (x->pg) {
        x->pg->c.xfer_errors++;
        if (cc == VX_CC_STALL)
            x->pg->c.stalls++;
    }
}

/* A refused TD: the Setup TRB first when the refused TRB is a later one, then the refused TRB itself */
static void td_halt(struct vxhci *x, struct vx_slot *sl, u32 cc, u32 site, const struct td_trb *tb, u32 k, u32 residual)
{
    if (k)
        trace(x, VXT_XFER, sid(x, sl), 1, 0, VXS_NONE, tb[0].t.param, tb[0].t.status, tb[0].t.ctrl);
    ep_halt(x, sl, 1, cc, site, &tb[k].t, tb[k].at, residual);
}

/* EP0's control request goes to the device on the slot's port: the keyboard (vusb) or vMSC. Anything vMSC does not serve is a Stall. */
static enum vusb_ctl dev_control(struct vxhci *x, const struct vx_slot *sl, const struct vusb_setup *su, u8 *buf, u32 *len)
{
    if (sl->port == 2) {
        struct vmsc_setup ms = {su->bmRequestType, su->bRequest, su->wValue, su->wIndex, su->wLength};

        return x->msc && vmsc_control(x->msc, &ms, buf, len) == VMSC_OK ? VUSB_CTL_OK : VUSB_CTL_STALL;
    }
    return vusb_control(x->dev, su, buf, len, rel_ms(x, x->now_us));
}

/* One EP0 control TD from the dequeue: Setup (IDT), Data and chained Normal TRBs, Event Data TRBs, Status. A Status chained
 * (CH) to Event Data TRBs ends the TD at the first of them without CH (xHCI 4.11.2.2, 6.4.1.2.3: Windows chains every stage to
 * one). A TD whose last TRB is not on the ring yet is left untouched. Returns true when a TD was consumed. */
static bool td_run(struct vxhci *x, struct vx_slot *sl, struct vxhci_ep *e, u32 *budget)
{
    struct td_trb tb[TD_MAX];
    struct ring_cur c = {e->deq, e->dcs};
    struct vusb_setup s;
    u32 n = 0, need = 1, i, len = 0, total = 0, first = 0, rem, bytes = 0;
    bool in = false, skip = false, past_status = false, done;
    u32 site, si = 0; /* si: the Status TRB */

    for (;;) {
        struct vxhci_trb t;
        u32 type;
        bool bad;

        if (!ring_peek(x, &c, &t, budget))
            return false;
        type = VX_TRB_TYPE(t.ctrl);
        tb[n].t = t;
        tb[n].at = c.at;
        c.at += 16;
        n++;
        bad = n == 1 ? (type != VX_TRB_SETUP || !(t.ctrl & VX_TRB_IDT))
                     : past_status ? type != VX_TRB_EVDATA
                                   : !(type == VX_TRB_DATA || type == VX_TRB_NORMAL || type == VX_TRB_EVDATA || type == VX_TRB_STATUS);
        site = bad ? (n == 1 ? VXS_TD_FIRST : past_status ? VXS_TD_AFTER_STATUS : VXS_TD_TYPE) : VXS_TD_LONG;
        if (type == VX_TRB_STATUS) {
            past_status = true;
            si = n - 1;
        }
        done = past_status && !(t.ctrl & VX_TRB_CH);
        if (bad || (n == TD_MAX && !done)) { /* the TD ends in the Status, or in the last Event Data chained to it */
            if (!ev_room(x, 1)) {
                x->xfer_wait = true;
                return false;
            }
            td_halt(x, sl, VX_CC_TRB_ERROR, site, tb, n - 1, 0);
            return false;
        }
        if (done)
            break;
        if (n > 1 && ((t.ctrl & (VX_TRB_IOC | VX_TRB_ISP)) || type == VX_TRB_EVDATA))
            need++;
    }
    if (!ev_room(x, need + 1)) { /* every TRB may post one event; the Status too */
        x->xfer_wait = true;
        return false;
    }
    s.bmRequestType = (u8)tb[0].t.param;
    s.bRequest = (u8)(tb[0].t.param >> 8);
    s.wValue = (u16)(tb[0].t.param >> 16);
    s.wIndex = (u16)(tb[0].t.param >> 32);
    s.wLength = (u16)(tb[0].t.param >> 48);
    for (i = 1; i < n - 1; i++) { /* the data stage: OUT data is read before the device sees the request */
        u32 type = VX_TRB_TYPE(tb[i].t.ctrl), l = tb[i].t.status & 0x1FFFF;
        bool idt = tb[i].t.ctrl & VX_TRB_IDT;

        if (type != VX_TRB_DATA && type != VX_TRB_NORMAL)
            continue;
        if (!first) {
            first = i;
            in = type == VX_TRB_DATA && (tb[i].t.ctrl & VX_TRB_DIR_IN);
        }
        if ((type == VX_TRB_NORMAL && first == i) || (in && idt) || (idt && l > 8) || (!in && total + l > sizeof x->xbuf)) {
            u32 st = type == VX_TRB_NORMAL && first == i ? VXS_TD_NORMAL_FIRST : in && idt ? VXS_TD_IN_IDT : idt && l > 8 ? VXS_TD_IDT_LEN : VXS_TD_OUT_LEN;

            td_halt(x, sl, VX_CC_TRB_ERROR, st, tb, i, 0);
            return false;
        }
        if (!in && idt)
            memcpy(x->xbuf + total, &tb[i].t.param, l);
        else if (!in && l && !gread(x, tb[i].t.param, x->xbuf + total, l))
            return false;
        total += in ? 0 : l;
    }
    len = total;
    if (dev_control(x, sl, &s, x->xbuf, &len) != VUSB_CTL_OK) {
        i = first ? first : si; /* the stage that stalled: the Data, or the Status when there is no data */
        td_halt(x, sl, VX_CC_STALL, VXS_TD_STALL, tb, i, first ? tb[i].t.status & 0x1FFFF : 0);
        return false;
    }
    if (len > sizeof x->xbuf)
        len = sizeof x->xbuf;
    rem = len;
    for (i = 1; i < n; i++) {
        u32 type = VX_TRB_TYPE(tb[i].t.ctrl), l = tb[i].t.status & 0x1FFFF, f = tb[i].t.ctrl, nn;

        if (type == VX_TRB_DATA || type == VX_TRB_NORMAL) {
            if (skip) /* after a short packet the rest of the data stage is skipped (xHCI 4.10.1.1) */
                continue;
            nn = in ? (rem < l ? rem : l) : l;
            if (in && nn && !gwrite(x, tb[i].t.param, x->xbuf + (len - rem), nn))
                return false;
            rem -= in ? nn : 0;
            bytes += nn;
            if (nn < l) {
                skip = true;
                if (f & (VX_TRB_ISP | VX_TRB_IOC))
                    tev(x, sl, 1, tb[i].at, VX_CC_SHORT_PACKET, l - nn, 0);
            } else if (f & VX_TRB_IOC) {
                tev(x, sl, 1, tb[i].at, VX_CC_SUCCESS, 0, 0);
            }
        } else if (type == VX_TRB_EVDATA) { /* xHCI 4.11.5.2: the event carries the Event Data and the bytes so far */
            if (f & VX_TRB_IOC)
                tev(x, sl, 1, tb[i].t.param, VX_CC_SUCCESS, bytes, VX_TRB_ED);
            bytes = 0; /* the accumulator counts from the last Event Data TRB */
        } else if (f & VX_TRB_IOC) {
            tev(x, sl, 1, tb[i].at, VX_CC_SUCCESS, 0, 0);
        }
    }
    if (x->hce)
        return false;
    e->deq = tb[n - 1].at + 16;
    e->dcs = tb[n - 1].t.ctrl & VX_TRB_C;
    trace(x, VXT_XFER, sid(x, sl), 1, VX_CC_SUCCESS, VXS_NONE, tb[0].t.param, tb[0].t.status, tb[0].t.ctrl);
    if (x->pg)
        x->pg->c.xfers++;
    return true;
}

static void ep0_run(struct vxhci *x, struct vx_slot *sl)
{
    struct vxhci_ep *e = &sl->ep[1];
    u32 budget = XFER_BUDGET;

    while (e->state == VX_EP_RUNNING && !x->hce && td_run(x, sl, e, &budget))
        ;
}

/* The waiting interrupt-IN TD (up to IN_CHAIN_MAX TRBs, chained by CH: Normal, Event Data and No Op TRBs, Links followed) gets the
 * device's next report, if it has one. xHCI 4.11.5.2: the Event Data TRB's Transfer Event (when it has IOC) carries ED=1, its own
 * parameter as the TRB Pointer, and the bytes moved since the last Event Data TRB; a Normal or No Op TRB makes an event only with
 * IOC (a Normal also on a short packet with ISP). The report is spread over the Normal TRBs in order. A TD without a Normal TRB
 * needs no report and completes at once. The dequeue moves past the whole TD. */
static void in_run(struct vxhci *x, struct vx_slot *sl, u32 dci)
{
    struct vxhci_ep *e = &sl->ep[dci];
    u32 budget = XFER_BUDGET;

    while (e->state == VX_EP_RUNNING && !x->hce) {
        struct vxhci_trb t[IN_CHAIN_MAX];
        struct ring_cur c = {e->deq, e->dcs};
        u64 at[IN_CHAIN_MAX];
        u32 k = 0, total = 0, need = 0, rlen = 0, rem, moved = 0, left, last, j;
        bool data = false, shorted = false;
        u8 rep[8];

        do {
            u32 type;

            if (!ring_peek(x, &c, &t[k], &budget))
                return;
            if (!k) {
                e->deq = c.at; /* a Link in front of the TRB is behind us */
                e->dcs = c.cyc;
                if (!e->seen) {
                    e->seen = true;
                    if (x->pg)
                        x->pg->c.in_trbs++;
                    mark(x, VX_MS_FIRST_IN);
                }
            }
            at[k] = c.at;
            c.at += 16;
            type = VX_TRB_TYPE(t[k].ctrl);
            if ((type != VX_TRB_NORMAL && type != VX_TRB_EVDATA && type != VX_TRB_NOOP) || (type == VX_TRB_NORMAL && (t[k].ctrl & VX_TRB_IDT)) ||
                (k == IN_CHAIN_MAX - 1 && (t[k].ctrl & VX_TRB_CH))) {
                if (!ev_room(x, 1)) {
                    x->xfer_wait = true;
                    return;
                }
                ep_halt(x, sl, dci, VX_CC_TRB_ERROR, VXS_IN_TRB, &t[k], at[k], 0);
                return;
            }
            if (type == VX_TRB_NORMAL) {
                data = true;
                total += t[k].status & 0x1FFFF;
            }
            if (type == VX_TRB_NORMAL ? (t[k].ctrl & (VX_TRB_IOC | VX_TRB_ISP)) : (t[k].ctrl & VX_TRB_IOC))
                need++;
        } while (t[k++].ctrl & VX_TRB_CH);
        last = k - 1;
        if (!ev_room(x, need)) { /* before the device gives its report up */
            x->xfer_wait = true;
            return;
        }
        if (data && (!x->dev || !vusb_in(x->dev, dci / 2, rep, sizeof rep, &rlen, rel_ms(x, x->now_us))))
            return; /* nothing to send: the TD keeps waiting */
        if (rlen > sizeof rep)
            rlen = sizeof rep;
        rem = rlen;
        left = total;
        for (j = 0; j < k; j++) {
            u32 type = VX_TRB_TYPE(t[j].ctrl), f = t[j].ctrl, l = t[j].status & 0x1FFFF, n;

            if (type == VX_TRB_NORMAL) {
                if (shorted) /* after a short packet the rest of the TD's data is skipped */
                    continue;
                n = rem < l ? rem : l;
                if (n && !gwrite(x, t[j].param, rep + (rlen - rem), n))
                    return;
                rem -= n;
                moved += n;
                left -= n;
                if (n < l) {
                    shorted = true;
                    if (f & (VX_TRB_ISP | VX_TRB_IOC))
                        tev(x, sl, dci, at[j], VX_CC_SHORT_PACKET, left, 0);
                } else if (f & VX_TRB_IOC) {
                    tev(x, sl, dci, at[j], VX_CC_SUCCESS, 0, 0);
                }
            } else if (type == VX_TRB_EVDATA) {
                if (f & VX_TRB_IOC)
                    tev(x, sl, dci, t[j].param, shorted ? VX_CC_SHORT_PACKET : VX_CC_SUCCESS, moved, VX_TRB_ED);
                moved = 0; /* the accumulator counts from the last Event Data TRB */
            } else if (!shorted && (f & VX_TRB_IOC)) {
                tev(x, sl, dci, at[j], VX_CC_SUCCESS, 0, 0);
            }
        }
        e->deq = at[last] + 16;
        e->dcs = t[last].ctrl & VX_TRB_C;
        e->seen = false;
        if (x->pg) {
            x->pg->c.xfers++;
            if (data)
                x->pg->c.reports_done++;
        }
        if (data)
            mark(x, VX_MS_FIRST_REPORT);
    }
}

#define BULK_TD_MAX 64  /* TRBs of one bulk TD (Windows splits a 64 KiB buffer at page borders: up to 17) */
#define BULK_BUDGET 160 /* TRB reads per call: a TD of BULK_TD_MAX TRBs, Links and the next TD's first TRB */

/* A bulk TD of vMSC's endpoint (DCI 3 IN, DCI 4 OUT): a chain of Normal and Event Data TRBs (CH), Links followed. It is complete only when
 * its last TRB (no CH) is on the ring; a TD still being queued is left untouched. The whole TD is done on this one call: first a scan
 * (types, length, events needed, room for them), then the move. IN: data comes from vmsc_bulk_in as one stream of pieces (`*src` of the
 * model, the LUN image or its CSW buffer) that is memcpy'd into the TRBs' buffers; a piece that is not a multiple of 512 is a short packet,
 * which ends the TD (the rest is skipped, the TRB gets a Short Packet event with the residue when it has ISP or IOC). OUT: the TRBs' bytes are
 * gathered into packets of at most 512 bytes (a CBW is one packet) for vmsc_bulk_out. Every buffer is read or written through gread/gwrite:
 * outside the guest's RAM is HCE. A Stall from the model halts the endpoint with a Stall event on the TRB (xHCI 4.10.2.1); a NAK before the
 * first byte moved leaves the TD waiting (e->seen: the pump retries); a NAK after it is a USB Transaction Error. */
static void bulk_run(struct vxhci *x, struct vx_slot *sl, u32 dci)
{
    struct vxhci_ep *e = &sl->ep[dci];
    const bool in = dci == 3;
    u32 budget = BULK_BUDGET;

    while (e->state == VX_EP_RUNNING && !x->hce && x->msc) {
        struct ring_cur c = {e->deq, e->dcs};
        struct vxhci_trb t;
        u32 n = 0, total = 0, need = 0, evs, rem, moved = 0, pk = 0, piece_left = 0;
        const u8 *piece = NULL;
        bool moved_any = false, piece_short = false, short_end = false;
        u8 last_cyc = 0;
        u64 at, last_at = 0;

        do { /* scan */
            u32 type;

            if (!ring_peek(x, &c, &t, &budget))
                return;
            if (!n) {
                e->deq = c.at; /* a Link in front of the TRB is behind us */
                e->dcs = c.cyc;
            }
            at = c.at;
            c.at += 16;
            type = VX_TRB_TYPE(t.ctrl);
            if ((type != VX_TRB_NORMAL && type != VX_TRB_EVDATA) || (type == VX_TRB_NORMAL && (t.ctrl & VX_TRB_IDT)) ||
                (n == BULK_TD_MAX - 1 && (t.ctrl & VX_TRB_CH))) {
                if (!ev_room(x, 1)) {
                    x->xfer_wait = true;
                    return;
                }
                ep_halt(x, sl, dci, VX_CC_TRB_ERROR, VXS_IN_TRB, &t, at, 0);
                return;
            }
            if (type == VX_TRB_NORMAL) {
                total += t.status & 0x1FFFF;
                need += !!(t.ctrl & (VX_TRB_IOC | VX_TRB_ISP));
            } else {
                need += !!(t.ctrl & VX_TRB_IOC);
            }
            n++;
        } while (t.ctrl & VX_TRB_CH);
        if (!ev_room(x, need + 1)) { /* the one more is the Halt event of an error half way */
            x->xfer_wait = true;
            return;
        }
        evs = need;
        rem = total;
        c = (struct ring_cur){e->deq, e->dcs};
        for (u32 k = 0, b2 = BULK_BUDGET; k < n; k++) {
            u32 type, f, l, off = 0;

            if (!ring_peek(x, &c, &t, &b2))
                return; /* the guest took the TD back while it was being run */
            at = c.at;
            c.at += 16;
            last_at = at;
            last_cyc = t.ctrl & VX_TRB_C;
            type = VX_TRB_TYPE(t.ctrl);
            f = t.ctrl;
            l = t.status & 0x1FFFF;
            if (type == VX_TRB_EVDATA) { /* xHCI 4.11.5.2: the event carries the Event Data and the bytes since the last one */
                if ((f & VX_TRB_IOC) && evs) {
                    evs--;
                    tev(x, sl, dci, t.param, short_end && rem ? VX_CC_SHORT_PACKET : VX_CC_SUCCESS, moved, VX_TRB_ED);
                }
                moved = 0;
                continue;
            }
            if (short_end && rem) /* after a short packet the rest of the TD is skipped */
                continue;
            while (off < l && rem) {
                if (in) {
                    u32 take;

                    if (!piece_left) {
                        enum vmsc_rc rc = vmsc_bulk_in(x->msc, rem, &piece, &piece_left);

                        if (rc != VMSC_OK) {
                            if (rc == VMSC_NAK && !moved_any) {
                                e->seen = true;
                                return;
                            }
                            ep_halt(x, sl, dci, rc == VMSC_NAK ? VX_CC_USB_TXN_ERROR : VX_CC_STALL, VXS_NONE, &t, at, l - off);
                            return;
                        }
                        piece_short = !piece_left || piece_left % VMSC_BULK_MPS;
                        moved_any = true;
                    }
                    take = piece_left < l - off ? piece_left : l - off;
                    if (take > rem)
                        take = rem;
                    if (take && !gwrite(x, t.param + off, piece, take))
                        return;
                    piece += take;
                    piece_left -= take;
                    off += take;
                    rem -= take;
                    moved += take;
                    if (!piece_left && piece_short)
                        short_end = true;
                    if (short_end)
                        break;
                } else {
                    u32 nn = l - off < VMSC_BULK_MPS - pk ? l - off : VMSC_BULK_MPS - pk;

                    if (nn > rem)
                        nn = rem;
                    if (!gread(x, t.param + off, x->xbuf + pk, nn))
                        return;
                    pk += nn;
                    off += nn;
                    rem -= nn;
                    moved += nn;
                    if (pk == VMSC_BULK_MPS || !rem) {
                        enum vmsc_rc rc = vmsc_bulk_out(x->msc, x->xbuf, pk);

                        pk = 0;
                        if (rc != VMSC_OK) {
                            if (rc == VMSC_NAK && !moved_any) {
                                e->seen = true;
                                return;
                            }
                            ep_halt(x, sl, dci, rc == VMSC_NAK ? VX_CC_USB_TXN_ERROR : VX_CC_STALL, VXS_NONE, &t, at, l - off);
                            return;
                        }
                        moved_any = true;
                    }
                }
            }
            if (short_end && rem) {
                if ((f & (VX_TRB_ISP | VX_TRB_IOC)) && evs) { /* the scan counted this TRB's event; a TD the guest edited since gets no more */
                    evs--;
                    tev(x, sl, dci, at, VX_CC_SHORT_PACKET, l - off, 0);
                }
            } else if ((f & VX_TRB_IOC) && evs) {
                evs--;
                tev(x, sl, dci, at, VX_CC_SUCCESS, 0, 0);
            }
        }
        if (x->hce)
            return;
        e->deq = last_at + 16;
        e->dcs = last_cyc;
        e->seen = false;
        if (x->pg)
            x->pg->c.xfers++;
    }
}

static void vxhci_kick_ep(struct vxhci *x, struct vx_slot *sl, u32 dci)
{
    struct vxhci_ep *e = &sl->ep[dci];

    if (e->state != VX_EP_RUNNING)
        return;
    if (dci == 1 && e->type == VX_EP_TYPE_CONTROL)
        ep0_run(x, sl);
    else if (sl->port == 2 && ((dci == 3 && e->type == VX_EP_TYPE_BULK_IN) || (dci == 4 && e->type == VX_EP_TYPE_BULK_OUT)))
        bulk_run(x, sl, dci);
    else if (sl->port != 2 && (dci & 1) && e->type == VX_EP_TYPE_INT_IN)
        in_run(x, sl, dci);
}

void vxhci_pump(struct vxhci *x, u64 now_us)
{
    x->now_us = now_us;
    if (x->pg)
        x->pg->c.pumps++;
    if (x->hce || !running(x))
        return;
    for (u32 n = 0; n < VX_SLOTS; n++) {
        struct vx_slot *sl = &x->slot[n];

        if (!sl->on)
            continue;
        for (u32 dci = 3; dci < 32; dci++)
            if (sl->ep[dci].seen) /* a TRB waits: only then can a report (or vMSC's next packet) complete anything */
                vxhci_kick_ep(x, sl, dci);
    }
}

static void doorbell1(struct vxhci *x, u32 id, u32 target)
{
    struct vx_slot *sl = slot_of(x, id);
    struct vxhci_ep *e;

    if (x->hce || !running(x) || !sl || target < 1 || target > 31)
        return;
    e = &sl->ep[target];
    if (e->state == VX_EP_STOPPED) {
        e->state = VX_EP_RUNNING;
        ep_out_state(x, sl, target);
    }
    if (e->state == VX_EP_RUNNING)
        vxhci_kick_ep(x, sl, target);
}

/* An ERDP write (either dword): EHB, IP again if events remain, then whatever waited for room */
static void erdp_act(struct vxhci *x)
{
    if (x->ehb_clr) {
        x->ehb_clr = false;
        x->erdp[0] &= ~VX_ERDP_EHB;
        if (er_pending(x))
            x->iman |= VX_IMAN_IP;
    }
    flush_events(x);
    if (x->cr_wait && !x->hce) {
        x->cr_wait = false;
        cmd_ring_run(x);
    }
    if (x->xfer_wait && !x->hce) {
        x->xfer_wait = false;
        for (u32 n = 0; n < VX_SLOTS; n++)
            for (u32 dci = 1; dci < 32 && x->slot[n].on; dci++)
                vxhci_kick_ep(x, &x->slot[n], dci);
    }
}

/* ---- the port (xHCI 5.4.8) ---- */

static void port_changed(struct vxhci *x, u32 p) /* owe a Port Status Change event for port p + 1; a halted controller reports it at RS 0->1 */
{
    if (!running(x))
        return;
    x->psc_pending |= (u8)(1u << p);
    flush_events(x);
}

static void wr_portsc(struct vxhci *x, u32 p, u32 v)
{
    u32 *ps = &x->portsc[p];

    if (p == 0 ? !x->dev : !x->msc)
        return;
    *ps = (*ps & ~(v & VX_PORTSC_CHANGE) & ~VX_PORTSC_WAKE) | (v & VX_PORTSC_WAKE);
    if (v & VX_PORTSC_PR) {
        *ps = (*ps & ~(VX_PORTSC_PR | VX_PORTSC_PLS)) | VX_PORTSC_PED | VX_PORTSC_PRC;
        port_dev_reset(x, p + 1);
        if (!p)
            mark(x, VX_MS_PORT_RESET);
        port_changed(x, p);
    } else if (v & VX_PORTSC_PED) {
        *ps = (*ps & ~(VX_PORTSC_PED | VX_PORTSC_PLS)) | VX_PORTSC_PLS_DISABLED;
    }
}

/* One register dword; *known false for an offset the model does not have */
static u32 rd32(struct vxhci *x, u32 off, u64 now_us, bool *known)
{
    *known = true;
    if (off >= VX_PORTSC && off < VX_PORTSC + VX_PORT_STRIDE * VX_PORTS) /* PORTSC, then PORTPMSC, PORTLI, PORTHLPMC reading 0 */
        return (off - VX_PORTSC) % VX_PORT_STRIDE ? 0 : x->portsc[(off - VX_PORTSC) / VX_PORT_STRIDE];
    switch (off) {
    case VX_CAP_HDR: return VX_CAP_VAL;
    case VX_HCSPARAMS1: return VX_HCSPARAMS1_VAL;
    case VX_HCSPARAMS2: case VX_HCSPARAMS3: case VX_HCCPARAMS2: return 0;
    case VX_HCCPARAMS1: return VX_HCCPARAMS1_VAL;
    case VX_DBOFF: return VX_DBOFF_VAL;
    case VX_RTSOFF: return VX_RTSOFF_VAL;
    case VX_USBCMD: return x->usbcmd;
    case VX_USBSTS: return x->usbsts;
    case VX_PAGESIZE: return 1;
    case VX_DNCTRL: return x->dnctrl;
    case VX_CRCR: return x->crr ? 8 : 0; /* CRR only */
    case VX_CRCR + 4: return 0;
    case VX_DCBAAP: return x->dcbaap[0];
    case VX_DCBAAP + 4: return x->dcbaap[1];
    case VX_CONFIG: return x->config;
    case VX_MFINDEX: return mfindex(x, now_us);
    case VX_IMAN: return x->iman;
    case VX_IMOD: return x->imod;
    case VX_ERSTSZ: return x->erstsz;
    case VX_ERSTBA: return x->erstba[0];
    case VX_ERSTBA + 4: return x->erstba[1];
    case VX_ERDP: return x->erdp[0];
    case VX_ERDP + 4: return x->erdp[1];
    case VX_DB0: case VX_DB1: case VX_DB2: return 0;
    case VX_USBLEGSUP: return x->usblegsup;
    case VX_USBLEGCTLSTS: return x->usblegctlsts;
    case VX_XPROTO0: return VX_XPROTO0_VAL;
    case VX_XPROTO1: return VX_XPROTO1_VAL;
    case VX_XPROTO2: return VX_XPROTO2_VAL;
    case VX_XPROTO3: return 0;
    default: *known = false; return 0;
    }
}

void vxhci_gicd_write(struct vxhci *x, u32 off, u32 size, u64 val, u64 now_us)
{
    u32 intid = x->pg ? x->pg->intid : 0, word_off = VX_GICD_ISENABLER + 4 * (intid / 32), bit = intid % 32;

    if (!x->pg || (size != 4 && size != 8) || off > word_off || word_off >= off + size)
        return;
    if (val >> (bit + 8 * (word_off - off)) & 1)
        vinput_ms_mark(x->pg, VX_MS_IRQ_ENABLE, rel_ms(x, now_us));
}

static void wr_usbcmd(struct vxhci *x, u32 v, u64 now_us)
{
    bool was = running(x);

    if (v & VX_CMD_HCRST) {
        reset_regs(x);
        port_dev_reset(x, 1);
        port_dev_reset(x, 2);
        mark(x, VX_MS_HCRST);
        return;
    }
    x->usbcmd = v & (VX_CMD_RS | VX_CMD_INTE | VX_CMD_HSEE | VX_CMD_EWE);
    if ((v & VX_CMD_RS) && !was) {
        x->usbsts &= ~VX_STS_HCH;
        x->run_us = now_us;
        mark(x, VX_MS_RUN);
        for (u32 p = 0; p < VX_PORTS; p++)
            if (x->portsc[p] & VX_PORTSC_CHANGE)
                port_changed(x, p);
    } else if (!(v & VX_CMD_RS) && was) {
        x->mf_frozen = mfindex(x, now_us);
        x->usbsts |= VX_STS_HCH;
        x->crr = false;
    }
}

/* returns false for an offset the model does not have */
static bool wr32(struct vxhci *x, u32 off, u32 v, u64 now_us)
{
    if (off >= VX_PORTSC && off < VX_PORTSC + VX_PORT_STRIDE * VX_PORTS) { /* the power-management, link and HLPM registers are write-ignored */
        if (!((off - VX_PORTSC) % VX_PORT_STRIDE))
            wr_portsc(x, (off - VX_PORTSC) / VX_PORT_STRIDE, v);
        return true;
    }
    switch (off) {
    case VX_USBCMD: wr_usbcmd(x, v, now_us); return true;
    case VX_USBSTS: x->usbsts &= ~(v & (VX_STS_HSE | VX_STS_EINT | VX_STS_PCD | VX_STS_SRE)); return true;
    case VX_DNCTRL: x->dnctrl = v & 0xFFFF; return true;
    case VX_DCBAAP: x->dcbaap[0] = v & ~0x3Fu; return true;
    case VX_DCBAAP + 4: x->dcbaap[1] = v; return true;
    case VX_CRCR:
        if (!x->crr) {
            x->cr_deq = (x->cr_deq & ~0xFFFFFFFFULL) | (v & ~0x3Fu);
            x->cr_ccs = v & VX_CRCR_RCS;
        } else if (v & VX_CRCR_STOP) { /* CS or CA while running: the ring stops (no command is ever in flight) */
            x->crr = false;
            x->cr_wait = false;
            x->crs_pending = true;
            flush_events(x);
        }
        return true;
    case VX_CRCR + 4:
        if (!x->crr)
            x->cr_deq = (x->cr_deq & 0xFFFFFFFFULL) | (u64)v << 32;
        return true;
    case VX_CONFIG: x->config = v & 0x3FF; return true;
    case VX_IMAN: x->iman = (x->iman & ~(v & VX_IMAN_IP) & ~VX_IMAN_IE) | (v & VX_IMAN_IE); return true;
    case VX_IMOD: x->imod = v; return true;
    case VX_ERSTSZ: x->erstsz = v & 0xFFFF; return true;
    case VX_ERSTBA: x->erstba[0] = v & ~0x3Fu; return true;
    case VX_ERSTBA + 4: x->erstba[1] = v; erstba_act(x); return true; /* acts once, with both halves */
    case VX_ERDP: /* EHB is RW1C; the model never reads ERDP as a pointer to guest memory, so a low-dword write acts alone */
        x->erdp[0] = (v & ~VX_ERDP_EHB) | (x->erdp[0] & VX_ERDP_EHB);
        x->ehb_clr = v & VX_ERDP_EHB;
        erdp_act(x);
        return true;
    case VX_ERDP + 4: x->erdp[1] = v; erdp_act(x); return true;
    case VX_DB0: case VX_DB1: case VX_DB2:
        if (x->pg)
            x->pg->c.doorbells++;
        if (off == VX_DB0)
            cmd_ring_run(x);
        else
            doorbell1(x, (off - VX_DB0) / 4, v & 0xFF);
        return true;
    case VX_USBLEGSUP: x->usblegsup = (x->usblegsup & ~VX_USBLEGSUP_OS) | (v & VX_USBLEGSUP_OS); return true;
    /* read-only or write-ignored but present: the capabilities, the port power-management registers, the legacy
     * control/status register and the supported-protocol block */
    case VX_CAP_HDR: case VX_HCSPARAMS1: case VX_HCSPARAMS2: case VX_HCSPARAMS3: case VX_HCCPARAMS1: case VX_DBOFF:
    case VX_RTSOFF: case VX_HCCPARAMS2: case VX_PAGESIZE:
    case VX_MFINDEX: case VX_USBLEGCTLSTS: case VX_XPROTO0:
    case VX_XPROTO1: case VX_XPROTO2: case VX_XPROTO3:
        return true;
    default:
        return false;
    }
}

static void note(struct vxhci *x, u32 off, u32 size, bool write, u64 val, bool unknown, u64 now_us)
{
    struct vinput_page *pg = x->pg;

    if (!pg)
        return;
    if (write)
        pg->c.mmio_writes++;
    else
        pg->c.mmio_reads++;
    if (unknown)
        pg->c.mmio_unknown++;
    vinput_ms_mark(pg, VX_MS_MMIO, rel_ms(x, now_us));
    if (pg->c.log_n < VINPUT_LOG_SLOTS) {
        struct vinput_mmio_rec *r = &pg->log[pg->c.log_n];

        r->off = off;
        r->size = (u8)size;
        r->write = write;
        r->val = val;
        pg->c.log_n++; /* the row is complete before it is counted */
    }
    mirror(x);
}

u64 vxhci_read(struct vxhci *x, u32 off, u32 size, u64 now_us)
{
    u64 val = 0;
    bool unknown = false, k;

    x->now_us = now_us;
    if ((size != 1 && size != 2 && size != 4 && size != 8) || (off & (size - 1))) {
        unknown = true;
    } else if (size == 8) {
        u32 lo = rd32(x, off, now_us, &k), hi;

        unknown = !k;
        hi = rd32(x, off + 4, now_us, &k);
        unknown |= !k;
        val = (u64)hi << 32 | lo;
    } else {
        u32 d = rd32(x, off & ~3u, now_us, &k);

        unknown = !k;
        d >>= (off & 3) * 8;
        val = size == 4 ? d : size == 2 ? (d & 0xFFFF) : (d & 0xFF);
    }
    note(x, off, size, false, val, unknown, now_us);
    return val;
}

void vxhci_write(struct vxhci *x, u32 off, u32 size, u64 val, u64 now_us)
{
    bool unknown = false;

    x->now_us = now_us;
    if ((size != 4 && size != 8) || (off & (size - 1))) {
        unknown = true;
    } else {
        unknown = !wr32(x, off, (u32)val, now_us);
        if (size == 8)
            unknown |= !wr32(x, off + 4, (u32)(val >> 32), now_us);
    }
    note(x, off, size, true, val, unknown, now_us);
}
